#pragma once

#include <QByteArray>
#include <QList>
#include <QSslSocket>
#include <QString>
#include <QStringList>

struct ImapFolder {
    QString rawPath;
    QString displayPath;
    QString delimiter;
    QStringList attributes;
    bool selectable = true;
};

struct ImapFetchMessage {
    quint64 uid = 0;
    QString xGmMsgId;
    QString xGmThrId;
    QStringList flags;
    QStringList gmLabels;
    qint64 internalDateMs = 0;
    qint64 rfcSize = 0;
    QByteArray headerBytes;
    QByteArray bodyBytes;
};

struct ImapCommandResult {
    bool ok = false;
    bool authError = false;
    bool networkError = false;
    QString statusTag; // OK, NO, BAD
    QString statusText;
    QList<QByteArray> untaggedLines;
    QList<QList<QByteArray>> untaggedLiterals;
};

class ImapClient {
public:
    ImapClient() = default;
    ~ImapClient();

    bool connectAndLogin(const QString &host, quint16 port, bool useTls,
                         const QString &user, const QString &password,
                         QString *errorOut = nullptr, bool *authErrorOut = nullptr);
    void disconnect();
    bool isConnected() const;

    QStringList capabilities() const { return m_capabilities; }
    bool hasCapability(const QString &cap) const;

    bool listFolders(QList<ImapFolder> *foldersOut, QString *errorOut = nullptr);
    bool selectMailbox(const QString &rawMailbox, quint64 *uidNextOut = nullptr, QString *errorOut = nullptr);
    bool searchUids(const QString &criteria, QList<quint64> *uidsOut, QString *errorOut = nullptr);
    bool fetchMessages(const QString &uidSeq, const QString &items,
                       QList<ImapFetchMessage> *out, QString *errorOut = nullptr);
    bool uidStore(const QString &uidSeq, const QString &action, const QString &value, QString *errorOut = nullptr);
    bool uidMoveOrCopy(const QString &uidSeq, const QString &destRawMailbox, QString *errorOut = nullptr);
    bool uidExpunge(const QString &uidSeq, QString *errorOut = nullptr);

    ImapCommandResult runCommand(const QString &command);

    static QString encodeMutf7(const QString &input);
    static QString decodeMutf7(const QString &input);
    static QString quoteImapString(const QString &raw);
    static QStringList parseQuotedList(const QByteArray &slice);
    static ImapFetchMessage parseFetchLine(const QByteArray &line, const QList<QByteArray> &literals);

private:
    bool readLineWithTimeout(QByteArray *lineOut, int timeoutMs = 25000);
    bool readExactWithTimeout(int bytes, QByteArray *out, int timeoutMs = 25000);
    bool waitForGreeting(QString *errorOut);

    QSslSocket *m_sock = nullptr;
    QByteArray m_readBuf;
    QStringList m_capabilities;
    int m_tagSeq = 0;
};
