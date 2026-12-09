#include "db_store.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>

namespace {

QString textCol(sqlite3_stmt *stmt, int col) {
    const unsigned char *txt = sqlite3_column_text(stmt, col);
    return txt ? QString::fromUtf8(reinterpret_cast<const char *>(txt), sqlite3_column_bytes(stmt, col)) : QString();
}

void bindStr(sqlite3_stmt *stmt, int idx, const QString &val) {
    const QByteArray utf8 = val.toUtf8();
    sqlite3_bind_text(stmt, idx, utf8.constData(), utf8.size(), SQLITE_TRANSIENT);
}

int roleSortOrder(const QString &role) {
    if (role == "inbox")
        return 0;
    if (role == "starred")
        return 1;
    if (role == "sent")
        return 2;
    if (role == "drafts")
        return 3;
    if (role == "archive")
        return 4;
    if (role == "junk")
        return 5;
    if (role == "trash")
        return 6;
    if (role == "scheduled")
        return 7;
    if (role == "snoozed")
        return 8;
    if (role == "memos")
        return 9;
    return 100;
}

QString emailListToPlain(const QList<EmailAddress> &list) {
    QStringList parts;
    for (const auto &addr : list)
        parts << addr.formatted();
    return parts.join(", ");
}

} // namespace

DbStore::DbStore(const QString &dbPath)
    : m_dbPath(dbPath.isEmpty()
                   ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/mailien.db"
                   : dbPath) {}

DbStore::~DbStore() {
    QMutexLocker lock(&m_mutex);
    if (m_db) {
        sqlite3_close_v2(m_db);
        m_db = nullptr;
    }
}

bool DbStore::open(QString *errorOut) {
    QMutexLocker lock(&m_mutex);
    if (m_db)
        return true;
    if (m_dbPath != ":memory:")
        QDir().mkpath(QFileInfo(m_dbPath).absolutePath());

    const int rc = sqlite3_open_v2(m_dbPath.toUtf8().constData(), &m_db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        if (errorOut)
            *errorOut = m_db ? QString::fromUtf8(sqlite3_errmsg(m_db)) : QString("sqlite3_open_v2 failed");
        if (m_db) {
            sqlite3_close_v2(m_db);
            m_db = nullptr;
        }
        return false;
    }
    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA synchronous=NORMAL;");
    exec("PRAGMA foreign_keys=ON;");
    exec("PRAGMA busy_timeout=5000;");
    return initSchema(errorOut);
}

bool DbStore::exec(const QString &sql, QString *errorOut) const {
    char *errMsg = nullptr;
    const int rc = sqlite3_exec(m_db, sql.toUtf8().constData(), nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        if (errorOut)
            *errorOut = errMsg ? QString::fromUtf8(errMsg) : QString::fromUtf8(sqlite3_errmsg(m_db));
        if (errMsg)
            sqlite3_free(errMsg);
        return false;
    }
    return true;
}

bool DbStore::initSchema(QString *errorOut) {
    static const char *schema = R"sql(
        CREATE TABLE IF NOT EXISTS accounts (
            id TEXT PRIMARY KEY,
            provider TEXT NOT NULL,
            display_name TEXT,
            email TEXT NOT NULL,
            server_url TEXT,
            caldav_url TEXT,
            carddav_url TEXT,
            has_app_password INTEGER NOT NULL DEFAULT 0,
            oauth_client_id TEXT,
            status TEXT NOT NULL DEFAULT 'ok',
            last_error TEXT,
            last_sync_at INTEGER NOT NULL DEFAULT 0,
            sort_order INTEGER NOT NULL DEFAULT 0,
            extra_json TEXT
        );

        CREATE TABLE IF NOT EXISTS identities (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_id TEXT,
            name TEXT,
            email TEXT NOT NULL,
            reply_to TEXT,
            signature_html TEXT,
            is_default INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS mailboxes (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_id TEXT NOT NULL,
            name TEXT NOT NULL,
            full_path TEXT,
            parent_remote_id TEXT,
            role TEXT,
            color TEXT,
            sort_order INTEGER NOT NULL DEFAULT 0,
            total_count INTEGER NOT NULL DEFAULT 0,
            unread_count INTEGER NOT NULL DEFAULT 0,
            UNIQUE(account_id, remote_id)
        );

        CREATE TABLE IF NOT EXISTS threads (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_thread_id TEXT NOT NULL,
            subject TEXT,
            snippet TEXT,
            participants_json TEXT,
            last_message_at INTEGER NOT NULL DEFAULT 0,
            message_count INTEGER NOT NULL DEFAULT 0,
            unread_count INTEGER NOT NULL DEFAULT 0,
            is_starred INTEGER NOT NULL DEFAULT 0,
            has_attachments INTEGER NOT NULL DEFAULT 0,
            UNIQUE(account_id, remote_thread_id)
        );

        CREATE INDEX IF NOT EXISTS idx_threads_last ON threads(last_message_at DESC);
        CREATE INDEX IF NOT EXISTS idx_threads_account ON threads(account_id, last_message_at DESC);

        CREATE TABLE IF NOT EXISTS messages (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            thread_id TEXT NOT NULL REFERENCES threads(id) ON DELETE CASCADE,
            remote_id TEXT NOT NULL,
            remote_thread_id TEXT NOT NULL,
            rfc_message_id TEXT,
            in_reply_to TEXT,
            references_hdr TEXT,
            from_name TEXT,
            from_email TEXT,
            to_json TEXT,
            cc_json TEXT,
            bcc_json TEXT,
            to_text TEXT,
            subject TEXT,
            snippet TEXT,
            body_text TEXT,
            body_html TEXT,
            date_ms INTEGER NOT NULL DEFAULT 0,
            is_read INTEGER NOT NULL DEFAULT 0,
            is_starred INTEGER NOT NULL DEFAULT 0,
            is_draft INTEGER NOT NULL DEFAULT 0,
            has_attachments INTEGER NOT NULL DEFAULT 0,
            has_remote_images INTEGER NOT NULL DEFAULT 0,
            size_bytes INTEGER NOT NULL DEFAULT 0,
            UNIQUE(account_id, remote_id)
        );

        CREATE INDEX IF NOT EXISTS idx_messages_thread ON messages(thread_id, date_ms ASC);
        CREATE INDEX IF NOT EXISTS idx_messages_account_date ON messages(account_id, date_ms DESC);

        CREATE TABLE IF NOT EXISTS message_mailboxes (
            message_id TEXT NOT NULL REFERENCES messages(id) ON DELETE CASCADE,
            mailbox_id TEXT NOT NULL REFERENCES mailboxes(id) ON DELETE CASCADE,
            PRIMARY KEY(message_id, mailbox_id)
        );

        CREATE INDEX IF NOT EXISTS idx_mm_mailbox ON message_mailboxes(mailbox_id, message_id);

        CREATE TABLE IF NOT EXISTS attachments (
            id TEXT PRIMARY KEY,
            message_id TEXT NOT NULL REFERENCES messages(id) ON DELETE CASCADE,
            part_id TEXT,
            blob_id TEXT,
            filename TEXT,
            mime_type TEXT,
            size_bytes INTEGER NOT NULL DEFAULT 0,
            content_id TEXT,
            is_inline INTEGER NOT NULL DEFAULT 0,
            local_cache_path TEXT
        );

        CREATE TABLE IF NOT EXISTS drafts (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_draft_id TEXT,
            identity_id TEXT,
            reply_to_message_id TEXT,
            thread_remote_id TEXT,
            to_json TEXT,
            cc_json TEXT,
            bcc_json TEXT,
            subject TEXT,
            body_html TEXT,
            body_text TEXT,
            attachments_json TEXT,
            updated_at INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS outbox_ops (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            op_type TEXT NOT NULL,
            target_ids_json TEXT NOT NULL,
            payload_json TEXT,
            status TEXT NOT NULL DEFAULT 'pending',
            error_text TEXT,
            attempts INTEGER NOT NULL DEFAULT 0,
            created_at INTEGER NOT NULL DEFAULT 0,
            updated_at INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS sync_state (
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            scope TEXT NOT NULL,
            cursor TEXT,
            updated_at INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY(account_id, scope)
        );

        CREATE TABLE IF NOT EXISTS settings (
            key TEXT PRIMARY KEY,
            value TEXT
        );

        CREATE VIRTUAL TABLE IF NOT EXISTS messages_fts USING fts5(
            subject,
            from_name,
            from_email,
            to_text,
            body_text,
            content='messages',
            content_rowid='rowid'
        );

        CREATE TRIGGER IF NOT EXISTS messages_ai AFTER INSERT ON messages BEGIN
            INSERT INTO messages_fts(rowid, subject, from_name, from_email, to_text, body_text)
            VALUES (new.rowid, new.subject, new.from_name, new.from_email, new.to_text, new.body_text);
        END;

        CREATE TRIGGER IF NOT EXISTS messages_ad AFTER DELETE ON messages BEGIN
            INSERT INTO messages_fts(messages_fts, rowid, subject, from_name, from_email, to_text, body_text)
            VALUES ('delete', old.rowid, old.subject, old.from_name, old.from_email, old.to_text, old.body_text);
        END;

        CREATE TRIGGER IF NOT EXISTS messages_au AFTER UPDATE ON messages BEGIN
            INSERT INTO messages_fts(messages_fts, rowid, subject, from_name, from_email, to_text, body_text)
            VALUES ('delete', old.rowid, old.subject, old.from_name, old.from_email, old.to_text, old.body_text);
            INSERT INTO messages_fts(rowid, subject, from_name, from_email, to_text, body_text)
            VALUES (new.rowid, new.subject, new.from_name, new.from_email, new.to_text, new.body_text);
        END;

        PRAGMA user_version = 1;
    )sql";
    return exec(QString::fromUtf8(schema), errorOut);
}

QString DbStore::emailListToJson(const QList<EmailAddress> &list) {
    QJsonArray arr;
    for (const auto &item : list) {
        QJsonObject obj;
        obj["name"] = item.name;
        obj["email"] = item.email;
        arr.append(obj);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QList<EmailAddress> DbStore::emailListFromJson(const QString &json) {
    QList<EmailAddress> out;
    const auto arr = QJsonDocument::fromJson(json.toUtf8()).array();
    for (const auto &v : arr) {
        const auto obj = v.toObject();
        EmailAddress addr;
        addr.name = obj.value("name").toString();
        addr.email = obj.value("email").toString();
        if (!addr.email.isEmpty() || !addr.name.isEmpty())
            out << addr;
    }
    return out;
}

QString DbStore::makeFtsQuery(const QString &raw) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty())
        return {};
    const QStringList words = trimmed.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
    QStringList tokens;
    for (QString w : words) {
        w.replace('"', "\"\"");
        if (!w.isEmpty())
            tokens << QString("\"%1\"*").arg(w);
    }
    return tokens.join(" AND ");
}

bool DbStore::upsertAccount(const AccountRecord &account) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = R"sql(
        INSERT INTO accounts(id, provider, display_name, email, server_url, caldav_url, carddav_url,
                             has_app_password, oauth_client_id, status, last_error, last_sync_at, sort_order, extra_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(id) DO UPDATE SET
            provider = excluded.provider,
            display_name = excluded.display_name,
            email = excluded.email,
            server_url = excluded.server_url,
            caldav_url = excluded.caldav_url,
            carddav_url = excluded.carddav_url,
            has_app_password = excluded.has_app_password,
            oauth_client_id = excluded.oauth_client_id,
            status = excluded.status,
            last_error = excluded.last_error,
            last_sync_at = excluded.last_sync_at,
            sort_order = excluded.sort_order,
            extra_json = excluded.extra_json;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, account.id);
    bindStr(stmt, 2, account.provider);
    bindStr(stmt, 3, account.displayName);
    bindStr(stmt, 4, account.email);
    bindStr(stmt, 5, account.serverUrl);
    bindStr(stmt, 6, account.caldavUrl);
    bindStr(stmt, 7, account.carddavUrl);
    sqlite3_bind_int(stmt, 8, account.hasAppPassword ? 1 : 0);
    bindStr(stmt, 9, account.oauthClientId);
    bindStr(stmt, 10, account.status);
    bindStr(stmt, 11, account.lastError);
    sqlite3_bind_int64(stmt, 12, account.lastSyncAt);
    sqlite3_bind_int(stmt, 13, account.sortOrder);
    bindStr(stmt, 14, account.extraJson);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

AccountRecord DbStore::account(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    AccountRecord rec;
    if (!m_db)
        return rec;
    const char *sql = "SELECT id, provider, display_name, email, server_url, caldav_url, carddav_url, "
                      "has_app_password, oauth_client_id, status, last_error, last_sync_at, sort_order, extra_json "
                      "FROM accounts WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return rec;
    bindStr(stmt, 1, accountId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        rec.id = textCol(stmt, 0);
        rec.provider = textCol(stmt, 1);
        rec.displayName = textCol(stmt, 2);
        rec.email = textCol(stmt, 3);
        rec.serverUrl = textCol(stmt, 4);
        rec.caldavUrl = textCol(stmt, 5);
        rec.carddavUrl = textCol(stmt, 6);
        rec.hasAppPassword = sqlite3_column_int(stmt, 7) != 0;
        rec.oauthClientId = textCol(stmt, 8);
        rec.status = textCol(stmt, 9);
        rec.lastError = textCol(stmt, 10);
        rec.lastSyncAt = sqlite3_column_int64(stmt, 11);
        rec.sortOrder = sqlite3_column_int(stmt, 12);
        rec.extraJson = textCol(stmt, 13);
    }
    sqlite3_finalize(stmt);
    return rec;
}

QList<AccountRecord> DbStore::accounts() const {
    QMutexLocker lock(&m_mutex);
    QList<AccountRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT id, provider, display_name, email, server_url, caldav_url, carddav_url, "
                      "has_app_password, oauth_client_id, status, last_error, last_sync_at, sort_order, extra_json "
                      "FROM accounts ORDER BY sort_order ASC, email ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AccountRecord rec;
        rec.id = textCol(stmt, 0);
        rec.provider = textCol(stmt, 1);
        rec.displayName = textCol(stmt, 2);
        rec.email = textCol(stmt, 3);
        rec.serverUrl = textCol(stmt, 4);
        rec.caldavUrl = textCol(stmt, 5);
        rec.carddavUrl = textCol(stmt, 6);
        rec.hasAppPassword = sqlite3_column_int(stmt, 7) != 0;
        rec.oauthClientId = textCol(stmt, 8);
        rec.status = textCol(stmt, 9);
        rec.lastError = textCol(stmt, 10);
        rec.lastSyncAt = sqlite3_column_int64(stmt, 11);
        rec.sortOrder = sqlite3_column_int(stmt, 12);
        rec.extraJson = textCol(stmt, 13);
        out << rec;
    }
    sqlite3_finalize(stmt);
    return out;
}

bool DbStore::updateAccountStatus(const QString &accountId, const QString &status, const QString &lastError,
                                  qint64 lastSyncAt) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = lastSyncAt >= 0
                          ? "UPDATE accounts SET status = ?, last_error = ?, last_sync_at = ? WHERE id = ?;"
                          : "UPDATE accounts SET status = ?, last_error = ? WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, status);
    bindStr(stmt, 2, lastError);
    if (lastSyncAt >= 0) {
        sqlite3_bind_int64(stmt, 3, lastSyncAt);
        bindStr(stmt, 4, accountId);
    } else {
        bindStr(stmt, 3, accountId);
    }
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::removeAccount(const QString &accountId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM accounts WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, accountId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::replaceIdentities(const QString &accountId, const QList<IdentityRecord> &list) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    // Preserve custom user signatures if matching remote_id or email already exists.
    QHash<QString, QString> existingSigs;
    for (const auto &old : identities(accountId)) {
        if (!old.signatureHtml.isEmpty())
            existingSigs.insert(old.remoteId.isEmpty() ? old.email : old.remoteId, old.signatureHtml);
    }
    sqlite3_stmt *del = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM identities WHERE account_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
        bindStr(del, 1, accountId);
        sqlite3_step(del);
        sqlite3_finalize(del);
    }
    const char *sql = R"sql(
        INSERT INTO identities(id, account_id, remote_id, name, email, reply_to, signature_html, is_default)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    sqlite3_stmt *ins = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &ins, nullptr) != SQLITE_OK) {
        exec("ROLLBACK;");
        return false;
    }
    for (const auto &item : list) {
        const QString id = item.id.isEmpty() ? QString("%1::id::%2").arg(accountId, item.remoteId.isEmpty() ? item.email : item.remoteId)
                                             : item.id;
        QString sig = item.signatureHtml;
        if (sig.isEmpty())
            sig = existingSigs.value(item.remoteId.isEmpty() ? item.email : item.remoteId);
        sqlite3_reset(ins);
        bindStr(ins, 1, id);
        bindStr(ins, 2, accountId);
        bindStr(ins, 3, item.remoteId);
        bindStr(ins, 4, item.name);
        bindStr(ins, 5, item.email);
        bindStr(ins, 6, item.replyTo);
        bindStr(ins, 7, sig);
        sqlite3_bind_int(ins, 8, item.isDefault ? 1 : 0);
        if (sqlite3_step(ins) != SQLITE_DONE) {
            sqlite3_finalize(ins);
            exec("ROLLBACK;");
            return false;
        }
    }
    sqlite3_finalize(ins);
    return exec("COMMIT;");
}

QList<IdentityRecord> DbStore::identities(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<IdentityRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT id, account_id, remote_id, name, email, reply_to, signature_html, is_default "
                      "FROM identities WHERE account_id = ? ORDER BY is_default DESC, email ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, accountId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        IdentityRecord rec;
        rec.id = textCol(stmt, 0);
        rec.accountId = textCol(stmt, 1);
        rec.remoteId = textCol(stmt, 2);
        rec.name = textCol(stmt, 3);
        rec.email = textCol(stmt, 4);
        rec.replyTo = textCol(stmt, 5);
        rec.signatureHtml = textCol(stmt, 6);
        rec.isDefault = sqlite3_column_int(stmt, 7) != 0;
        out << rec;
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<IdentityRecord> DbStore::allIdentities() const {
    QMutexLocker lock(&m_mutex);
    QList<IdentityRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT i.id, i.account_id, i.remote_id, i.name, i.email, i.reply_to, i.signature_html, i.is_default "
                      "FROM identities i JOIN accounts a ON a.id = i.account_id "
                      "ORDER BY a.sort_order ASC, i.is_default DESC, i.email ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        IdentityRecord rec;
        rec.id = textCol(stmt, 0);
        rec.accountId = textCol(stmt, 1);
        rec.remoteId = textCol(stmt, 2);
        rec.name = textCol(stmt, 3);
        rec.email = textCol(stmt, 4);
        rec.replyTo = textCol(stmt, 5);
        rec.signatureHtml = textCol(stmt, 6);
        rec.isDefault = sqlite3_column_int(stmt, 7) != 0;
        out << rec;
    }
    sqlite3_finalize(stmt);
    return out;
}

IdentityRecord DbStore::identity(const QString &identityId) const {
    QMutexLocker lock(&m_mutex);
    IdentityRecord rec;
    if (!m_db)
        return rec;
    const char *sql = "SELECT id, account_id, remote_id, name, email, reply_to, signature_html, is_default "
                      "FROM identities WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return rec;
    bindStr(stmt, 1, identityId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        rec.id = textCol(stmt, 0);
        rec.accountId = textCol(stmt, 1);
        rec.remoteId = textCol(stmt, 2);
        rec.name = textCol(stmt, 3);
        rec.email = textCol(stmt, 4);
        rec.replyTo = textCol(stmt, 5);
        rec.signatureHtml = textCol(stmt, 6);
        rec.isDefault = sqlite3_column_int(stmt, 7) != 0;
    }
    sqlite3_finalize(stmt);
    return rec;
}

bool DbStore::updateIdentitySignature(const QString &identityId, const QString &signatureHtml) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE identities SET signature_html = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, signatureHtml);
    bindStr(stmt, 2, identityId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::upsertMailboxes(const QString &accountId, const QList<MailboxRecord> &list, bool pruneMissing) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    QSet<QString> keepRemoteIds;
    const char *sql = R"sql(
        INSERT INTO mailboxes(id, account_id, remote_id, name, full_path, parent_remote_id, role, color, sort_order, total_count, unread_count)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_id) DO UPDATE SET
            name = excluded.name,
            full_path = excluded.full_path,
            parent_remote_id = excluded.parent_remote_id,
            role = excluded.role,
            color = excluded.color,
            sort_order = excluded.sort_order,
            total_count = excluded.total_count,
            unread_count = excluded.unread_count;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        exec("ROLLBACK;");
        return false;
    }
    for (const auto &mb : list) {
        const QString id = mb.id.isEmpty() ? QString("%1::mb::%2").arg(accountId, mb.remoteId) : mb.id;
        keepRemoteIds.insert(mb.remoteId);
        sqlite3_reset(stmt);
        bindStr(stmt, 1, id);
        bindStr(stmt, 2, accountId);
        bindStr(stmt, 3, mb.remoteId);
        bindStr(stmt, 4, mb.name);
        bindStr(stmt, 5, mb.fullPath.isEmpty() ? mb.name : mb.fullPath);
        bindStr(stmt, 6, mb.parentRemoteId);
        bindStr(stmt, 7, mb.role);
        bindStr(stmt, 8, mb.color);
        sqlite3_bind_int(stmt, 9, mb.sortOrder);
        sqlite3_bind_int(stmt, 10, mb.totalCount);
        sqlite3_bind_int(stmt, 11, mb.unreadCount);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            exec("ROLLBACK;");
            return false;
        }
    }
    sqlite3_finalize(stmt);

    if (pruneMissing) {
        QStringList existingRemote;
        sqlite3_stmt *sel = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT remote_id FROM mailboxes WHERE account_id = ?;", -1, &sel, nullptr) == SQLITE_OK) {
            bindStr(sel, 1, accountId);
            while (sqlite3_step(sel) == SQLITE_ROW)
                existingRemote << textCol(sel, 0);
            sqlite3_finalize(sel);
        }
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM mailboxes WHERE account_id = ? AND remote_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
            for (const QString &rid : existingRemote) {
                if (!keepRemoteIds.contains(rid)) {
                    sqlite3_reset(del);
                    bindStr(del, 1, accountId);
                    bindStr(del, 2, rid);
                    sqlite3_step(del);
                }
            }
            sqlite3_finalize(del);
        }
    }
    return exec("COMMIT;");
}

QList<MailboxRecord> DbStore::mailboxes(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<MailboxRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT id, account_id, remote_id, name, full_path, parent_remote_id, role, color, sort_order, total_count, unread_count "
                      "FROM mailboxes WHERE account_id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, accountId);
    QHash<QString, MailboxRecord> byRemote;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MailboxRecord mb;
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
        byRemote.insert(mb.remoteId, mb);
        out << mb;
    }
    sqlite3_finalize(stmt);

    // Compute tree depth for nested custom labels.
    for (auto &mb : out) {
        int depth = 0;
        QString parent = mb.parentRemoteId;
        QSet<QString> seen;
        while (!parent.isEmpty() && byRemote.contains(parent) && !seen.contains(parent)) {
            seen.insert(parent);
            ++depth;
            parent = byRemote.value(parent).parentRemoteId;
        }
        mb.depth = depth;
    }

    std::sort(out.begin(), out.end(), [](const MailboxRecord &a, const MailboxRecord &b) {
        const int ra = roleSortOrder(a.role);
        const int rb = roleSortOrder(b.role);
        if (ra != rb)
            return ra < rb;
        if (a.sortOrder != b.sortOrder)
            return a.sortOrder < b.sortOrder;
        return a.fullPath.compare(b.fullPath, Qt::CaseInsensitive) < 0;
    });
    return out;
}

MailboxRecord DbStore::mailbox(const QString &mailboxId) const {
    QMutexLocker lock(&m_mutex);
    MailboxRecord mb;
    if (!m_db)
        return mb;
    const char *sql = "SELECT id, account_id, remote_id, name, full_path, parent_remote_id, role, color, sort_order, total_count, unread_count "
                      "FROM mailboxes WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return mb;
    bindStr(stmt, 1, mailboxId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
    }
    sqlite3_finalize(stmt);
    return mb;
}

MailboxRecord DbStore::mailboxByRemoteId(const QString &accountId, const QString &remoteId) const {
    QMutexLocker lock(&m_mutex);
    MailboxRecord mb;
    if (!m_db)
        return mb;
    const char *sql = "SELECT id, account_id, remote_id, name, full_path, parent_remote_id, role, color, sort_order, total_count, unread_count "
                      "FROM mailboxes WHERE account_id = ? AND remote_id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return mb;
    bindStr(stmt, 1, accountId);
    bindStr(stmt, 2, remoteId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
    }
    sqlite3_finalize(stmt);
    return mb;
}

MailboxRecord DbStore::mailboxByRole(const QString &accountId, const QString &role) const {
    QMutexLocker lock(&m_mutex);
    MailboxRecord mb;
    if (!m_db)
        return mb;
    const char *sql = "SELECT id, account_id, remote_id, name, full_path, parent_remote_id, role, color, sort_order, total_count, unread_count "
                      "FROM mailboxes WHERE account_id = ? AND role = ? LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return mb;
    bindStr(stmt, 1, accountId);
    bindStr(stmt, 2, role);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
    }
    sqlite3_finalize(stmt);
    return mb;
}

int DbStore::unifiedUnreadCount(const QString &role) const {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return 0;
    const char *sql = nullptr;
    if (role == "starred") {
        sql = "SELECT COUNT(DISTINCT m.id) FROM messages m "
              "WHERE m.is_starred = 1 AND m.is_read = 0 "
              "AND NOT EXISTS (SELECT 1 FROM message_mailboxes mm JOIN mailboxes mb ON mb.id = mm.mailbox_id "
              "WHERE mm.message_id = m.id AND mb.role IN ('trash','junk'));";
    } else {
        sql = "SELECT COUNT(DISTINCT m.id) FROM messages m "
              "JOIN message_mailboxes mm ON mm.message_id = m.id "
              "JOIN mailboxes mb ON mb.id = mm.mailbox_id "
              "WHERE mb.role = ? AND m.is_read = 0;";
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    if (role != "starred")
        bindStr(stmt, 1, role);
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

void DbStore::recalculateMailboxCounts(const QString &accountId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return;
    const char *sql = R"sql(
        UPDATE mailboxes
        SET total_count = (
                SELECT COUNT(*) FROM message_mailboxes mm WHERE mm.mailbox_id = mailboxes.id
            ),
            unread_count = (
                SELECT COUNT(*) FROM message_mailboxes mm
                JOIN messages m ON m.id = mm.message_id
                WHERE mm.mailbox_id = mailboxes.id AND m.is_read = 0
            )
        WHERE account_id = ?;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        bindStr(stmt, 1, accountId);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

void DbStore::recalculateThreadRollup(const QString &threadId) {
    if (!m_db || threadId.isEmpty())
        return;
    const char *sel = R"sql(
        SELECT from_name, from_email, subject, snippet, date_ms, is_read, is_starred, has_attachments
        FROM messages WHERE thread_id = ? ORDER BY date_ms ASC;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sel, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    bindStr(stmt, 1, threadId);

    int msgCount = 0;
    int unread = 0;
    bool starred = false;
    bool hasAtt = false;
    qint64 lastMs = 0;
    QString subject;
    QString snippet;
    QList<EmailAddress> participants;
    QSet<QString> seenEmails;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ++msgCount;
        const QString fName = textCol(stmt, 0);
        const QString fEmail = textCol(stmt, 1);
        const QString subj = textCol(stmt, 2);
        const QString snip = textCol(stmt, 3);
        const qint64 d = sqlite3_column_int64(stmt, 4);
        const bool isRead = sqlite3_column_int(stmt, 5) != 0;
        const bool isStar = sqlite3_column_int(stmt, 6) != 0;
        const bool att = sqlite3_column_int(stmt, 7) != 0;

        if (!isRead)
            ++unread;
        starred = starred || isStar;
        hasAtt = hasAtt || att;
        if (d >= lastMs) {
            lastMs = d;
            if (!snip.isEmpty())
                snippet = snip;
        }
        if (subject.isEmpty() && !subj.isEmpty())
            subject = subj;
        const QString key = fEmail.trimmed().toLower();
        if (!key.isEmpty() && !seenEmails.contains(key)) {
            seenEmails.insert(key);
            participants << EmailAddress{fName, fEmail};
        } else if (key.isEmpty() && !fName.isEmpty() && !seenEmails.contains(fName)) {
            seenEmails.insert(fName);
            participants << EmailAddress{fName, fEmail};
        }
    }
    sqlite3_finalize(stmt);

    if (msgCount == 0) {
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM threads WHERE id = ?;", -1, &del, nullptr) == SQLITE_OK) {
            bindStr(del, 1, threadId);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
        return;
    }

    const char *upd = R"sql(
        UPDATE threads
        SET subject = ?, snippet = ?, participants_json = ?, last_message_at = ?,
            message_count = ?, unread_count = ?, is_starred = ?, has_attachments = ?
        WHERE id = ?;
    )sql";
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(m_db, upd, -1, &up, nullptr) == SQLITE_OK) {
        bindStr(up, 1, subject);
        bindStr(up, 2, snippet);
        bindStr(up, 3, emailListToJson(participants));
        sqlite3_bind_int64(up, 4, lastMs);
        sqlite3_bind_int(up, 5, msgCount);
        sqlite3_bind_int(up, 6, unread);
        sqlite3_bind_int(up, 7, starred ? 1 : 0);
        sqlite3_bind_int(up, 8, hasAtt ? 1 : 0);
        bindStr(up, 9, threadId);
        sqlite3_step(up);
        sqlite3_finalize(up);
    }
}

bool DbStore::upsertMessagesBatch(const QString &accountId, const QList<MessageRecord> &messages,
                                  bool recalculateCounts) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    if (messages.isEmpty())
        return true;

    exec("BEGIN IMMEDIATE;");

    // Cache remote mailbox id -> local mailbox id for this account.
    QHash<QString, QString> mbMap;
    for (const auto &mb : mailboxes(accountId))
        mbMap.insert(mb.remoteId, mb.id);

    QSet<QString> touchedThreads;

    const char *threadSql = R"sql(
        INSERT INTO threads(id, account_id, remote_thread_id, subject, snippet, last_message_at)
        VALUES (?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_thread_id) DO NOTHING;
    )sql";
    const char *msgSql = R"sql(
        INSERT INTO messages(id, account_id, thread_id, remote_id, remote_thread_id, rfc_message_id,
                             in_reply_to, references_hdr, from_name, from_email, to_json, cc_json, bcc_json,
                             to_text, subject, snippet, body_text, body_html, date_ms, is_read, is_starred,
                             is_draft, has_attachments, has_remote_images, size_bytes)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_id) DO UPDATE SET
            thread_id = excluded.thread_id,
            remote_thread_id = excluded.remote_thread_id,
            rfc_message_id = CASE WHEN excluded.rfc_message_id != '' THEN excluded.rfc_message_id ELSE messages.rfc_message_id END,
            in_reply_to = CASE WHEN excluded.in_reply_to != '' THEN excluded.in_reply_to ELSE messages.in_reply_to END,
            references_hdr = CASE WHEN excluded.references_hdr != '' THEN excluded.references_hdr ELSE messages.references_hdr END,
            from_name = excluded.from_name,
            from_email = excluded.from_email,
            to_json = excluded.to_json,
            cc_json = excluded.cc_json,
            bcc_json = excluded.bcc_json,
            to_text = excluded.to_text,
            subject = excluded.subject,
            snippet = CASE WHEN excluded.snippet != '' THEN excluded.snippet ELSE messages.snippet END,
            body_text = CASE WHEN excluded.body_text != '' THEN excluded.body_text ELSE messages.body_text END,
            body_html = CASE WHEN excluded.body_html != '' THEN excluded.body_html ELSE messages.body_html END,
            date_ms = excluded.date_ms,
            is_read = excluded.is_read,
            is_starred = excluded.is_starred,
            is_draft = excluded.is_draft,
            has_attachments = CASE WHEN excluded.has_attachments != 0 THEN 1 ELSE messages.has_attachments END,
            has_remote_images = CASE WHEN excluded.body_html != '' THEN excluded.has_remote_images ELSE messages.has_remote_images END,
            size_bytes = CASE WHEN excluded.size_bytes > 0 THEN excluded.size_bytes ELSE messages.size_bytes END;
    )sql";

    sqlite3_stmt *thStmt = nullptr;
    sqlite3_stmt *msgStmt = nullptr;
    sqlite3_stmt *delMmStmt = nullptr;
    sqlite3_stmt *insMmStmt = nullptr;
    sqlite3_stmt *delAttStmt = nullptr;
    sqlite3_stmt *insAttStmt = nullptr;

    if (sqlite3_prepare_v2(m_db, threadSql, -1, &thStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, msgSql, -1, &msgStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ?;", -1, &delMmStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &insMmStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, "DELETE FROM attachments WHERE message_id = ?;", -1, &delAttStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, "INSERT INTO attachments(id, message_id, part_id, blob_id, filename, mime_type, size_bytes, content_id, is_inline, local_cache_path) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);", -1, &insAttStmt, nullptr) != SQLITE_OK) {
        if (thStmt) sqlite3_finalize(thStmt);
        if (msgStmt) sqlite3_finalize(msgStmt);
        if (delMmStmt) sqlite3_finalize(delMmStmt);
        if (insMmStmt) sqlite3_finalize(insMmStmt);
        if (delAttStmt) sqlite3_finalize(delAttStmt);
        if (insAttStmt) sqlite3_finalize(insAttStmt);
        exec("ROLLBACK;");
        return false;
    }

    for (const auto &msg : messages) {
        const QString remoteThreadId = msg.remoteThreadId.isEmpty() ? msg.remoteId : msg.remoteThreadId;
        const QString threadId = msg.threadId.isEmpty() ? QString("%1::t::%2").arg(accountId, remoteThreadId) : msg.threadId;
        const QString msgId = msg.id.isEmpty() ? QString("%1::m::%2").arg(accountId, msg.remoteId) : msg.id;
        touchedThreads.insert(threadId);

        sqlite3_reset(thStmt);
        bindStr(thStmt, 1, threadId);
        bindStr(thStmt, 2, accountId);
        bindStr(thStmt, 3, remoteThreadId);
        bindStr(thStmt, 4, msg.subject);
        bindStr(thStmt, 5, msg.snippet);
        sqlite3_bind_int64(thStmt, 6, msg.dateMs);
        sqlite3_step(thStmt);

        const QString toText = (emailListToPlain(msg.to) + " " + emailListToPlain(msg.cc)).trimmed();

        sqlite3_reset(msgStmt);
        bindStr(msgStmt, 1, msgId);
        bindStr(msgStmt, 2, accountId);
        bindStr(msgStmt, 3, threadId);
        bindStr(msgStmt, 4, msg.remoteId);
        bindStr(msgStmt, 5, remoteThreadId);
        bindStr(msgStmt, 6, msg.rfcMessageId);
        bindStr(msgStmt, 7, msg.inReplyTo);
        bindStr(msgStmt, 8, msg.referencesHdr);
        bindStr(msgStmt, 9, msg.fromName);
        bindStr(msgStmt, 10, msg.fromEmail);
        bindStr(msgStmt, 11, emailListToJson(msg.to));
        bindStr(msgStmt, 12, emailListToJson(msg.cc));
        bindStr(msgStmt, 13, emailListToJson(msg.bcc));
        bindStr(msgStmt, 14, toText);
        bindStr(msgStmt, 15, msg.subject);
        bindStr(msgStmt, 16, msg.snippet);
        bindStr(msgStmt, 17, msg.bodyText);
        bindStr(msgStmt, 18, msg.bodyHtml);
        sqlite3_bind_int64(msgStmt, 19, msg.dateMs);
        sqlite3_bind_int(msgStmt, 20, msg.isRead ? 1 : 0);
        sqlite3_bind_int(msgStmt, 21, msg.isStarred ? 1 : 0);
        sqlite3_bind_int(msgStmt, 22, msg.isDraft ? 1 : 0);
        sqlite3_bind_int(msgStmt, 23, (msg.hasAttachments || !msg.attachments.isEmpty()) ? 1 : 0);
        sqlite3_bind_int(msgStmt, 24, msg.hasRemoteImages ? 1 : 0);
        sqlite3_bind_int64(msgStmt, 25, msg.sizeBytes);
        if (sqlite3_step(msgStmt) != SQLITE_DONE) {
            sqlite3_finalize(thStmt);
            sqlite3_finalize(msgStmt);
            sqlite3_finalize(delMmStmt);
            sqlite3_finalize(insMmStmt);
            sqlite3_finalize(delAttStmt);
            sqlite3_finalize(insAttStmt);
            exec("ROLLBACK;");
            return false;
        }

        sqlite3_reset(delMmStmt);
        bindStr(delMmStmt, 1, msgId);
        sqlite3_step(delMmStmt);

        for (const QString &remoteMbId : msg.remoteMailboxIds) {
            const QString localMbId = mbMap.value(remoteMbId);
            if (!localMbId.isEmpty()) {
                sqlite3_reset(insMmStmt);
                bindStr(insMmStmt, 1, msgId);
                bindStr(insMmStmt, 2, localMbId);
                sqlite3_step(insMmStmt);
            }
        }

        if (!msg.attachments.isEmpty() || !msg.bodyHtml.isEmpty() || !msg.bodyText.isEmpty()) {
            sqlite3_reset(delAttStmt);
            bindStr(delAttStmt, 1, msgId);
            sqlite3_step(delAttStmt);
            for (int i = 0; i < msg.attachments.size(); ++i) {
                const auto &att = msg.attachments.at(i);
                const QString attId = att.id.isEmpty() ? QString("%1::a::%2").arg(msgId).arg(i) : att.id;
                sqlite3_reset(insAttStmt);
                bindStr(insAttStmt, 1, attId);
                bindStr(insAttStmt, 2, msgId);
                bindStr(insAttStmt, 3, att.partId);
                bindStr(insAttStmt, 4, att.blobId);
                bindStr(insAttStmt, 5, att.filename);
                bindStr(insAttStmt, 6, att.mimeType);
                sqlite3_bind_int64(insAttStmt, 7, att.sizeBytes);
                bindStr(insAttStmt, 8, att.contentId);
                sqlite3_bind_int(insAttStmt, 9, att.isInline ? 1 : 0);
                bindStr(insAttStmt, 10, att.localCachePath);
                sqlite3_step(insAttStmt);
            }
        }
    }

    sqlite3_finalize(thStmt);
    sqlite3_finalize(msgStmt);
    sqlite3_finalize(delMmStmt);
    sqlite3_finalize(insMmStmt);
    sqlite3_finalize(delAttStmt);
    sqlite3_finalize(insAttStmt);

    for (const QString &tid : touchedThreads)
        recalculateThreadRollup(tid);
    if (recalculateCounts)
        recalculateMailboxCounts(accountId);
    return exec("COMMIT;");
}

bool DbStore::updateMessageBody(const QString &messageId, const QString &bodyText, const QString &bodyHtml,
                                bool hasRemoteImages, const QList<AttachmentRecord> &attachments) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    const char *sql = "UPDATE messages SET body_text = ?, body_html = ?, has_remote_images = ?, "
                      "has_attachments = CASE WHEN ? != 0 THEN 1 ELSE has_attachments END WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        exec("ROLLBACK;");
        return false;
    }
    bindStr(stmt, 1, bodyText);
    bindStr(stmt, 2, bodyHtml);
    sqlite3_bind_int(stmt, 3, hasRemoteImages ? 1 : 0);
    sqlite3_bind_int(stmt, 4, attachments.isEmpty() ? 0 : 1);
    bindStr(stmt, 5, messageId);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (!attachments.isEmpty()) {
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM attachments WHERE message_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
            bindStr(del, 1, messageId);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
        sqlite3_stmt *ins = nullptr;
        if (sqlite3_prepare_v2(m_db, "INSERT INTO attachments(id, message_id, part_id, blob_id, filename, mime_type, size_bytes, content_id, is_inline, local_cache_path) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
            for (int i = 0; i < attachments.size(); ++i) {
                const auto &att = attachments.at(i);
                const QString attId = att.id.isEmpty() ? QString("%1::a::%2").arg(messageId).arg(i) : att.id;
                sqlite3_reset(ins);
                bindStr(ins, 1, attId);
                bindStr(ins, 2, messageId);
                bindStr(ins, 3, att.partId);
                bindStr(ins, 4, att.blobId);
                bindStr(ins, 5, att.filename);
                bindStr(ins, 6, att.mimeType);
                sqlite3_bind_int64(ins, 7, att.sizeBytes);
                bindStr(ins, 8, att.contentId);
                sqlite3_bind_int(ins, 9, att.isInline ? 1 : 0);
                bindStr(ins, 10, att.localCachePath);
                sqlite3_step(ins);
            }
            sqlite3_finalize(ins);
        }
    }
    const MessageRecord m = message(messageId);
    if (!m.threadId.isEmpty())
        recalculateThreadRollup(m.threadId);
    return exec("COMMIT;");
}

bool DbStore::updateAttachmentCachePath(const QString &attachmentId, const QString &localPath) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE attachments SET local_cache_path = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, localPath);
    bindStr(stmt, 2, attachmentId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::deleteMessagesByRemoteIds(const QString &accountId, const QStringList &remoteIds) {
    QMutexLocker lock(&m_mutex);
    if (!m_db || remoteIds.isEmpty())
        return true;
    exec("BEGIN IMMEDIATE;");
    QSet<QString> touchedThreads;
    sqlite3_stmt *sel = nullptr;
    sqlite3_stmt *del = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT thread_id FROM messages WHERE account_id = ? AND remote_id = ?;", -1, &sel, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, "DELETE FROM messages WHERE account_id = ? AND remote_id = ?;", -1, &del, nullptr) != SQLITE_OK) {
        if (sel) sqlite3_finalize(sel);
        if (del) sqlite3_finalize(del);
        exec("ROLLBACK;");
        return false;
    }
    for (const QString &rid : remoteIds) {
        sqlite3_reset(sel);
        bindStr(sel, 1, accountId);
        bindStr(sel, 2, rid);
        while (sqlite3_step(sel) == SQLITE_ROW)
            touchedThreads.insert(textCol(sel, 0));

        sqlite3_reset(del);
        bindStr(del, 1, accountId);
        bindStr(del, 2, rid);
        sqlite3_step(del);
    }
    sqlite3_finalize(sel);
    sqlite3_finalize(del);
    for (const QString &tid : touchedThreads)
        recalculateThreadRollup(tid);
    if (account(accountId).provider == "gmail_imap" || accountId.startsWith("demo_"))
        recalculateMailboxCounts(accountId);
    return exec("COMMIT;");
}

bool DbStore::pruneAccountMessagesNotIn(const QString &accountId, const QStringList &keepRemoteIds) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    QSet<QString> keep(keepRemoteIds.begin(), keepRemoteIds.end());
    QStringList toDelete;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT remote_id FROM messages WHERE account_id = ?;", -1, &stmt, nullptr) == SQLITE_OK) {
        bindStr(stmt, 1, accountId);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const QString rid = textCol(stmt, 0);
            if (!keep.contains(rid))
                toDelete << rid;
        }
        sqlite3_finalize(stmt);
    }
    return deleteMessagesByRemoteIds(accountId, toDelete);
}

bool DbStore::updateMessageRemoteState(const QString &accountId, const QString &remoteId,
                                       const QStringList &remoteMailboxIds, bool isRead, bool isStarred) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    QString msgId;
    QString threadId;
    sqlite3_stmt *sel = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT id, thread_id FROM messages WHERE account_id = ? AND remote_id = ?;", -1, &sel, nullptr) == SQLITE_OK) {
        bindStr(sel, 1, accountId);
        bindStr(sel, 2, remoteId);
        if (sqlite3_step(sel) == SQLITE_ROW) {
            msgId = textCol(sel, 0);
            threadId = textCol(sel, 1);
        }
        sqlite3_finalize(sel);
    }
    if (msgId.isEmpty()) {
        exec("ROLLBACK;");
        return false;
    }

    sqlite3_stmt *upd = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE messages SET is_read = ?, is_starred = ? WHERE id = ?;", -1, &upd, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(upd, 1, isRead ? 1 : 0);
        sqlite3_bind_int(upd, 2, isStarred ? 1 : 0);
        bindStr(upd, 3, msgId);
        sqlite3_step(upd);
        sqlite3_finalize(upd);
    }

    QHash<QString, QString> mbMap;
    for (const auto &mb : mailboxes(accountId))
        mbMap.insert(mb.remoteId, mb.id);

    sqlite3_stmt *del = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
        bindStr(del, 1, msgId);
        sqlite3_step(del);
        sqlite3_finalize(del);
    }
    sqlite3_stmt *ins = nullptr;
    if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
        for (const QString &rid : remoteMailboxIds) {
            const QString localId = mbMap.value(rid);
            if (!localId.isEmpty()) {
                sqlite3_reset(ins);
                bindStr(ins, 1, msgId);
                bindStr(ins, 2, localId);
                sqlite3_step(ins);
            }
        }
        sqlite3_finalize(ins);
    }
    recalculateThreadRollup(threadId);
    recalculateMailboxCounts(accountId);
    return exec("COMMIT;");
}

QList<MailboxRecord> DbStore::labelsForMessage(const QString &messageId) const {
    QList<MailboxRecord> out;
    if (!m_db)
        return out;
    const char *sql = R"sql(
        SELECT mb.id, mb.account_id, mb.remote_id, mb.name, mb.full_path, mb.parent_remote_id,
               mb.role, mb.color, mb.sort_order, mb.total_count, mb.unread_count
        FROM mailboxes mb
        JOIN message_mailboxes mm ON mm.mailbox_id = mb.id
        WHERE mm.message_id = ?
        ORDER BY mb.sort_order ASC, mb.name ASC;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, messageId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MailboxRecord mb;
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
        out << mb;
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<MailboxRecord> DbStore::threadLabels(const QString &threadId) const {
    QMutexLocker lock(&m_mutex);
    QList<MailboxRecord> out;
    if (!m_db)
        return out;
    const char *sql = R"sql(
        SELECT DISTINCT mb.id, mb.account_id, mb.remote_id, mb.name, mb.full_path, mb.parent_remote_id,
                        mb.role, mb.color, mb.sort_order, mb.total_count, mb.unread_count
        FROM mailboxes mb
        JOIN message_mailboxes mm ON mm.mailbox_id = mb.id
        JOIN messages m ON m.id = mm.message_id
        WHERE m.thread_id = ?
        ORDER BY mb.sort_order ASC, mb.name ASC;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, threadId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MailboxRecord mb;
        mb.id = textCol(stmt, 0);
        mb.accountId = textCol(stmt, 1);
        mb.remoteId = textCol(stmt, 2);
        mb.name = textCol(stmt, 3);
        mb.fullPath = textCol(stmt, 4);
        mb.parentRemoteId = textCol(stmt, 5);
        mb.role = textCol(stmt, 6);
        mb.color = textCol(stmt, 7);
        mb.sortOrder = sqlite3_column_int(stmt, 8);
        mb.totalCount = sqlite3_column_int(stmt, 9);
        mb.unreadCount = sqlite3_column_int(stmt, 10);
        out << mb;
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<AttachmentRecord> DbStore::attachmentsForMessage(const QString &messageId) const {
    QList<AttachmentRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT id, message_id, part_id, blob_id, filename, mime_type, size_bytes, content_id, is_inline, local_cache_path "
                      "FROM attachments WHERE message_id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, messageId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AttachmentRecord att;
        att.id = textCol(stmt, 0);
        att.messageId = textCol(stmt, 1);
        att.partId = textCol(stmt, 2);
        att.blobId = textCol(stmt, 3);
        att.filename = textCol(stmt, 4);
        att.mimeType = textCol(stmt, 5);
        att.sizeBytes = sqlite3_column_int64(stmt, 6);
        att.contentId = textCol(stmt, 7);
        att.isInline = sqlite3_column_int(stmt, 8) != 0;
        att.localCachePath = textCol(stmt, 9);
        out << att;
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<ThreadRecord> DbStore::queryThreads(const QString &scope, const QString &filter,
                                          const QString &searchQuery, int limit, int offset) const {
    QMutexLocker lock(&m_mutex);
    QList<ThreadRecord> out;
    if (!m_db)
        return out;

    QStringList clauses;
    QStringList bindValues;

    const QString fts = makeFtsQuery(searchQuery);
    if (!fts.isEmpty()) {
        clauses << "EXISTS (SELECT 1 FROM messages m JOIN messages_fts fts ON fts.rowid = m.rowid "
                   "WHERE m.thread_id = t.id AND messages_fts MATCH ?)";
        bindValues << fts;
    }

    if (scope.startsWith("mailbox:")) {
        clauses << "EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "WHERE m.thread_id = t.id AND mm.mailbox_id = ?)";
        bindValues << scope.mid(8);
    } else if (scope == "unified:inbox") {
        if (fts.isEmpty()) {
            clauses << "EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                       "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role = 'inbox')";
        } else {
            clauses << "NOT EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                       "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role IN ('trash','junk'))";
        }
    } else if (scope == "unified:starred") {
        clauses << "t.is_starred = 1 AND NOT EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role IN ('trash','junk'))";
    } else if (scope == "unified:sent") {
        clauses << "EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role = 'sent')";
    } else if (scope == "unified:drafts") {
        clauses << "EXISTS (SELECT 1 FROM messages m LEFT JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "LEFT JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND (mb.role = 'drafts' OR m.is_draft = 1))";
    } else if (scope == "unified:trash") {
        clauses << "EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role = 'trash')";
    } else if (scope == "unified:archive") {
        clauses << "EXISTS (SELECT 1 FROM messages m WHERE m.thread_id = t.id) "
                   "AND NOT EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND mb.role IN ('inbox','trash','junk','drafts')) "
                   "AND EXISTS (SELECT 1 FROM messages m JOIN message_mailboxes mm ON mm.message_id = m.id "
                   "JOIN mailboxes mb ON mb.id = mm.mailbox_id WHERE m.thread_id = t.id AND (mb.role = 'archive' OR COALESCE(mb.role, '') = ''))";
    } else if (scope.startsWith("account:")) {
        const QStringList parts = scope.split(':');
        if (parts.size() >= 2) {
            clauses << "t.account_id = ?";
            bindValues << parts[1];
        }
    }

    if (filter == "unread")
        clauses << "t.unread_count > 0";
    else if (filter == "starred")
        clauses << "t.is_starred = 1";

    const QString whereSql = clauses.isEmpty() ? QString("1=1") : clauses.join(" AND ");
    const QString sql = QString(R"sql(
        SELECT t.id, t.account_id, a.email, a.provider, t.remote_thread_id, t.subject, t.snippet,
               t.participants_json, t.last_message_at, t.message_count, t.unread_count, t.is_starred, t.has_attachments
        FROM threads t
        JOIN accounts a ON a.id = t.account_id
        WHERE %1
        ORDER BY t.last_message_at DESC
        LIMIT ? OFFSET ?;
    )sql").arg(whereSql);

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    int idx = 1;
    for (const QString &val : bindValues)
        bindStr(stmt, idx++, val);
    sqlite3_bind_int(stmt, idx++, limit);
    sqlite3_bind_int(stmt, idx++, offset);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ThreadRecord tr;
        tr.id = textCol(stmt, 0);
        tr.accountId = textCol(stmt, 1);
        tr.accountEmail = textCol(stmt, 2);
        tr.provider = textCol(stmt, 3);
        tr.remoteThreadId = textCol(stmt, 4);
        tr.subject = textCol(stmt, 5);
        tr.snippet = textCol(stmt, 6);
        tr.participants = emailListFromJson(textCol(stmt, 7));
        tr.lastMessageAt = sqlite3_column_int64(stmt, 8);
        tr.messageCount = sqlite3_column_int(stmt, 9);
        tr.unreadCount = sqlite3_column_int(stmt, 10);
        tr.isStarred = sqlite3_column_int(stmt, 11) != 0;
        tr.hasAttachments = sqlite3_column_int(stmt, 12) != 0;
        out << tr;
    }
    sqlite3_finalize(stmt);

    for (auto &tr : out)
        tr.labels = threadLabels(tr.id);
    return out;
}

ThreadRecord DbStore::thread(const QString &threadId) const {
    QMutexLocker lock(&m_mutex);
    ThreadRecord tr;
    if (!m_db)
        return tr;
    const char *sql = R"sql(
        SELECT t.id, t.account_id, a.email, a.provider, t.remote_thread_id, t.subject, t.snippet,
               t.participants_json, t.last_message_at, t.message_count, t.unread_count, t.is_starred, t.has_attachments
        FROM threads t
        JOIN accounts a ON a.id = t.account_id
        WHERE t.id = ?;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return tr;
    bindStr(stmt, 1, threadId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        tr.id = textCol(stmt, 0);
        tr.accountId = textCol(stmt, 1);
        tr.accountEmail = textCol(stmt, 2);
        tr.provider = textCol(stmt, 3);
        tr.remoteThreadId = textCol(stmt, 4);
        tr.subject = textCol(stmt, 5);
        tr.snippet = textCol(stmt, 6);
        tr.participants = emailListFromJson(textCol(stmt, 7));
        tr.lastMessageAt = sqlite3_column_int64(stmt, 8);
        tr.messageCount = sqlite3_column_int(stmt, 9);
        tr.unreadCount = sqlite3_column_int(stmt, 10);
        tr.isStarred = sqlite3_column_int(stmt, 11) != 0;
        tr.hasAttachments = sqlite3_column_int(stmt, 12) != 0;
        tr.labels = threadLabels(tr.id);
    }
    sqlite3_finalize(stmt);
    return tr;
}

ThreadRecord DbStore::threadByRemoteId(const QString &accountId, const QString &remoteThreadId) const {
    return thread(QString("%1::t::%2").arg(accountId, remoteThreadId));
}

QList<MessageRecord> DbStore::threadMessages(const QString &threadId) const {
    QMutexLocker lock(&m_mutex);
    QList<MessageRecord> out;
    if (!m_db)
        return out;
    const char *sql = R"sql(
        SELECT id, account_id, thread_id, remote_id, remote_thread_id, rfc_message_id,
               in_reply_to, references_hdr, from_name, from_email, to_json, cc_json, bcc_json,
               subject, snippet, body_text, body_html, date_ms, is_read, is_starred, is_draft,
               has_attachments, has_remote_images, size_bytes
        FROM messages WHERE thread_id = ? ORDER BY date_ms ASC;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    bindStr(stmt, 1, threadId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MessageRecord m;
        m.id = textCol(stmt, 0);
        m.accountId = textCol(stmt, 1);
        m.threadId = textCol(stmt, 2);
        m.remoteId = textCol(stmt, 3);
        m.remoteThreadId = textCol(stmt, 4);
        m.rfcMessageId = textCol(stmt, 5);
        m.inReplyTo = textCol(stmt, 6);
        m.referencesHdr = textCol(stmt, 7);
        m.fromName = textCol(stmt, 8);
        m.fromEmail = textCol(stmt, 9);
        m.to = emailListFromJson(textCol(stmt, 10));
        m.cc = emailListFromJson(textCol(stmt, 11));
        m.bcc = emailListFromJson(textCol(stmt, 12));
        m.subject = textCol(stmt, 13);
        m.snippet = textCol(stmt, 14);
        m.bodyText = textCol(stmt, 15);
        m.bodyHtml = textCol(stmt, 16);
        m.dateMs = sqlite3_column_int64(stmt, 17);
        m.isRead = sqlite3_column_int(stmt, 18) != 0;
        m.isStarred = sqlite3_column_int(stmt, 19) != 0;
        m.isDraft = sqlite3_column_int(stmt, 20) != 0;
        m.hasAttachments = sqlite3_column_int(stmt, 21) != 0;
        m.hasRemoteImages = sqlite3_column_int(stmt, 22) != 0;
        m.sizeBytes = sqlite3_column_int64(stmt, 23);
        out << m;
    }
    sqlite3_finalize(stmt);

    for (auto &m : out) {
        m.labels = labelsForMessage(m.id);
        for (const auto &lb : m.labels)
            m.remoteMailboxIds << lb.remoteId;
        m.attachments = attachmentsForMessage(m.id);
    }
    return out;
}

MessageRecord DbStore::message(const QString &messageId) const {
    QMutexLocker lock(&m_mutex);
    MessageRecord m;
    if (!m_db)
        return m;
    const char *sql = R"sql(
        SELECT id, account_id, thread_id, remote_id, remote_thread_id, rfc_message_id,
               in_reply_to, references_hdr, from_name, from_email, to_json, cc_json, bcc_json,
               subject, snippet, body_text, body_html, date_ms, is_read, is_starred, is_draft,
               has_attachments, has_remote_images, size_bytes
        FROM messages WHERE id = ?;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return m;
    bindStr(stmt, 1, messageId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        m.id = textCol(stmt, 0);
        m.accountId = textCol(stmt, 1);
        m.threadId = textCol(stmt, 2);
        m.remoteId = textCol(stmt, 3);
        m.remoteThreadId = textCol(stmt, 4);
        m.rfcMessageId = textCol(stmt, 5);
        m.inReplyTo = textCol(stmt, 6);
        m.referencesHdr = textCol(stmt, 7);
        m.fromName = textCol(stmt, 8);
        m.fromEmail = textCol(stmt, 9);
        m.to = emailListFromJson(textCol(stmt, 10));
        m.cc = emailListFromJson(textCol(stmt, 11));
        m.bcc = emailListFromJson(textCol(stmt, 12));
        m.subject = textCol(stmt, 13);
        m.snippet = textCol(stmt, 14);
        m.bodyText = textCol(stmt, 15);
        m.bodyHtml = textCol(stmt, 16);
        m.dateMs = sqlite3_column_int64(stmt, 17);
        m.isRead = sqlite3_column_int(stmt, 18) != 0;
        m.isStarred = sqlite3_column_int(stmt, 19) != 0;
        m.isDraft = sqlite3_column_int(stmt, 20) != 0;
        m.hasAttachments = sqlite3_column_int(stmt, 21) != 0;
        m.hasRemoteImages = sqlite3_column_int(stmt, 22) != 0;
        m.sizeBytes = sqlite3_column_int64(stmt, 23);
        m.labels = labelsForMessage(m.id);
        for (const auto &lb : m.labels)
            m.remoteMailboxIds << lb.remoteId;
        m.attachments = attachmentsForMessage(m.id);
    }
    sqlite3_finalize(stmt);
    return m;
}

QStringList DbStore::threadMessageRemoteIds(const QString &threadId) const {
    QMutexLocker lock(&m_mutex);
    QStringList out;
    if (!m_db)
        return out;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT remote_id FROM messages WHERE thread_id = ? ORDER BY date_ms ASC;", -1, &stmt, nullptr) == SQLITE_OK) {
        bindStr(stmt, 1, threadId);
        while (sqlite3_step(stmt) == SQLITE_ROW)
            out << textCol(stmt, 0);
        sqlite3_finalize(stmt);
    }
    return out;
}

bool DbStore::applyLocalThreadMutation(const QString &threadId, const QString &opType, const QString &labelRemoteId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const ThreadRecord tr = thread(threadId);
    if (tr.id.isEmpty())
        return false;

    const QList<MessageRecord> msgs = threadMessages(threadId);
    if (msgs.isEmpty())
        return false;

    const MailboxRecord inboxMb = mailboxByRole(tr.accountId, "inbox");
    const MailboxRecord archiveMb = mailboxByRole(tr.accountId, "archive");
    const MailboxRecord trashMb = mailboxByRole(tr.accountId, "trash");
    const MailboxRecord junkMb = mailboxByRole(tr.accountId, "junk");
    const MailboxRecord targetLabelMb = labelRemoteId.isEmpty() ? MailboxRecord() : mailboxByRemoteId(tr.accountId, labelRemoteId);

    exec("BEGIN IMMEDIATE;");
    if (opType == "mark_read" || opType == "mark_unread") {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE messages SET is_read = ? WHERE thread_id = ?;", -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, opType == "mark_read" ? 1 : 0);
            bindStr(stmt, 2, threadId);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    } else if (opType == "star" || opType == "unstar") {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE messages SET is_starred = ? WHERE thread_id = ?;", -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, opType == "star" ? 1 : 0);
            bindStr(stmt, 2, threadId);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    } else if (opType == "purge") {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM messages WHERE thread_id = ?;", -1, &stmt, nullptr) == SQLITE_OK) {
            bindStr(stmt, 1, threadId);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    } else if (opType == "archive") {
        for (const auto &m : msgs) {
            if (!inboxMb.id.isEmpty()) {
                sqlite3_stmt *del = nullptr;
                if (sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ? AND mailbox_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
                    bindStr(del, 1, m.id);
                    bindStr(del, 2, inboxMb.id);
                    sqlite3_step(del);
                    sqlite3_finalize(del);
                }
            }
            bool hasNonInbox = false;
            for (const auto &lb : m.labels) {
                if (lb.id != inboxMb.id && lb.role != "inbox") {
                    hasNonInbox = true;
                    break;
                }
            }
            if (!hasNonInbox && !archiveMb.id.isEmpty()) {
                sqlite3_stmt *ins = nullptr;
                if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
                    bindStr(ins, 1, m.id);
                    bindStr(ins, 2, archiveMb.id);
                    sqlite3_step(ins);
                    sqlite3_finalize(ins);
                }
            }
        }
    } else if (opType == "trash" || opType == "spam") {
        const MailboxRecord &dest = (opType == "trash") ? trashMb : junkMb;
        if (!dest.id.isEmpty()) {
            for (const auto &m : msgs) {
                sqlite3_stmt *del = nullptr;
                if (sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
                    bindStr(del, 1, m.id);
                    sqlite3_step(del);
                    sqlite3_finalize(del);
                }
                sqlite3_stmt *ins = nullptr;
                if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
                    bindStr(ins, 1, m.id);
                    bindStr(ins, 2, dest.id);
                    sqlite3_step(ins);
                    sqlite3_finalize(ins);
                }
            }
        }
    } else if (opType == "untrash") {
        if (!trashMb.id.isEmpty()) {
            for (const auto &m : msgs) {
                sqlite3_stmt *del = nullptr;
                if (sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ? AND mailbox_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
                    bindStr(del, 1, m.id);
                    bindStr(del, 2, trashMb.id);
                    sqlite3_step(del);
                    sqlite3_finalize(del);
                }
                if (!inboxMb.id.isEmpty()) {
                    sqlite3_stmt *ins = nullptr;
                    if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
                        bindStr(ins, 1, m.id);
                        bindStr(ins, 2, inboxMb.id);
                        sqlite3_step(ins);
                        sqlite3_finalize(ins);
                    }
                }
            }
        }
    } else if (opType == "add_label" && !targetLabelMb.id.isEmpty()) {
        for (const auto &m : msgs) {
            sqlite3_stmt *ins = nullptr;
            if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
                bindStr(ins, 1, m.id);
                bindStr(ins, 2, targetLabelMb.id);
                sqlite3_step(ins);
                sqlite3_finalize(ins);
            }
        }
    } else if (opType == "remove_label" && !targetLabelMb.id.isEmpty()) {
        for (const auto &m : msgs) {
            sqlite3_stmt *del = nullptr;
            if (sqlite3_prepare_v2(m_db, "DELETE FROM message_mailboxes WHERE message_id = ? AND mailbox_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
                bindStr(del, 1, m.id);
                bindStr(del, 2, targetLabelMb.id);
                sqlite3_step(del);
                sqlite3_finalize(del);
            }
            int remaining = 0;
            sqlite3_stmt *cnt = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM message_mailboxes WHERE message_id = ?;", -1, &cnt, nullptr) == SQLITE_OK) {
                bindStr(cnt, 1, m.id);
                if (sqlite3_step(cnt) == SQLITE_ROW)
                    remaining = sqlite3_column_int(cnt, 0);
                sqlite3_finalize(cnt);
            }
            if (remaining == 0 && !archiveMb.id.isEmpty()) {
                sqlite3_stmt *ins = nullptr;
                if (sqlite3_prepare_v2(m_db, "INSERT OR IGNORE INTO message_mailboxes(message_id, mailbox_id) VALUES (?, ?);", -1, &ins, nullptr) == SQLITE_OK) {
                    bindStr(ins, 1, m.id);
                    bindStr(ins, 2, archiveMb.id);
                    sqlite3_step(ins);
                    sqlite3_finalize(ins);
                }
            }
        }
    }

    recalculateThreadRollup(threadId);
    const AccountRecord acc = account(tr.accountId);
    if (acc.provider == "gmail_imap" || tr.accountId.startsWith("demo_")) {
        recalculateMailboxCounts(tr.accountId);
    } else {
        auto adjustUnread = [&](const QString &mbId, int delta) {
            if (mbId.isEmpty() || delta == 0)
                return;
            sqlite3_stmt *adj = nullptr;
            if (sqlite3_prepare_v2(m_db, "UPDATE mailboxes SET unread_count = MAX(0, unread_count + ?) WHERE id = ?;", -1, &adj, nullptr) == SQLITE_OK) {
                sqlite3_bind_int(adj, 1, delta);
                bindStr(adj, 2, mbId);
                sqlite3_step(adj);
                sqlite3_finalize(adj);
            }
        };
        if (opType == "mark_read") {
            for (const auto &m : msgs)
                if (!m.isRead)
                    for (const auto &lb : m.labels)
                        adjustUnread(lb.id, -1);
        } else if (opType == "mark_unread") {
            for (const auto &m : msgs)
                if (m.isRead)
                    for (const auto &lb : m.labels)
                        adjustUnread(lb.id, 1);
        } else if (opType == "archive") {
            for (const auto &m : msgs)
                if (!m.isRead)
                    adjustUnread(inboxMb.id, -1);
        } else if (opType == "trash" || opType == "spam") {
            const MailboxRecord &dest = (opType == "trash") ? trashMb : junkMb;
            for (const auto &m : msgs) {
                if (!m.isRead) {
                    for (const auto &lb : m.labels)
                        adjustUnread(lb.id, -1);
                    adjustUnread(dest.id, 1);
                }
            }
        } else if (opType == "untrash") {
            for (const auto &m : msgs) {
                if (!m.isRead) {
                    adjustUnread(trashMb.id, -1);
                    adjustUnread(inboxMb.id, 1);
                }
            }
        }
    }
    return exec("COMMIT;");
}

bool DbStore::saveDraft(const DraftRecord &draft) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = R"sql(
        INSERT INTO drafts(id, account_id, remote_draft_id, identity_id, reply_to_message_id,
                           thread_remote_id, to_json, cc_json, bcc_json, subject, body_html,
                           body_text, attachments_json, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(id) DO UPDATE SET
            remote_draft_id = excluded.remote_draft_id,
            identity_id = excluded.identity_id,
            reply_to_message_id = excluded.reply_to_message_id,
            thread_remote_id = excluded.thread_remote_id,
            to_json = excluded.to_json,
            cc_json = excluded.cc_json,
            bcc_json = excluded.bcc_json,
            subject = excluded.subject,
            body_html = excluded.body_html,
            body_text = excluded.body_text,
            attachments_json = excluded.attachments_json,
            updated_at = excluded.updated_at;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QString id = draft.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : draft.id;
    bindStr(stmt, 1, id);
    bindStr(stmt, 2, draft.accountId);
    bindStr(stmt, 3, draft.remoteDraftId);
    bindStr(stmt, 4, draft.identityId);
    bindStr(stmt, 5, draft.replyToMessageId);
    bindStr(stmt, 6, draft.threadRemoteId);
    bindStr(stmt, 7, emailListToJson(draft.to));
    bindStr(stmt, 8, emailListToJson(draft.cc));
    bindStr(stmt, 9, emailListToJson(draft.bcc));
    bindStr(stmt, 10, draft.subject);
    bindStr(stmt, 11, draft.bodyHtml);
    bindStr(stmt, 12, draft.bodyText);
    QJsonArray attArr;
    for (const QString &p : draft.attachmentPaths)
        attArr.append(p);
    bindStr(stmt, 13, QString::fromUtf8(QJsonDocument(attArr).toJson(QJsonDocument::Compact)));
    sqlite3_bind_int64(stmt, 14, draft.updatedAt);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

DraftRecord DbStore::draft(const QString &draftId) const {
    QMutexLocker lock(&m_mutex);
    DraftRecord d;
    if (!m_db)
        return d;
    const char *sql = "SELECT id, account_id, remote_draft_id, identity_id, reply_to_message_id, "
                      "thread_remote_id, to_json, cc_json, bcc_json, subject, body_html, body_text, "
                      "attachments_json, updated_at FROM drafts WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return d;
    bindStr(stmt, 1, draftId);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        d.id = textCol(stmt, 0);
        d.accountId = textCol(stmt, 1);
        d.remoteDraftId = textCol(stmt, 2);
        d.identityId = textCol(stmt, 3);
        d.replyToMessageId = textCol(stmt, 4);
        d.threadRemoteId = textCol(stmt, 5);
        d.to = emailListFromJson(textCol(stmt, 6));
        d.cc = emailListFromJson(textCol(stmt, 7));
        d.bcc = emailListFromJson(textCol(stmt, 8));
        d.subject = textCol(stmt, 9);
        d.bodyHtml = textCol(stmt, 10);
        d.bodyText = textCol(stmt, 11);
        for (const auto &v : QJsonDocument::fromJson(textCol(stmt, 12).toUtf8()).array())
            d.attachmentPaths << v.toString();
        d.updatedAt = sqlite3_column_int64(stmt, 13);
    }
    sqlite3_finalize(stmt);
    return d;
}

QList<DraftRecord> DbStore::drafts(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<DraftRecord> out;
    if (!m_db)
        return out;
    const char *sql = accountId.isEmpty()
                          ? "SELECT id, account_id, remote_draft_id, identity_id, reply_to_message_id, "
                            "thread_remote_id, to_json, cc_json, bcc_json, subject, body_html, body_text, "
                            "attachments_json, updated_at FROM drafts ORDER BY updated_at DESC;"
                          : "SELECT id, account_id, remote_draft_id, identity_id, reply_to_message_id, "
                            "thread_remote_id, to_json, cc_json, bcc_json, subject, body_html, body_text, "
                            "attachments_json, updated_at FROM drafts WHERE account_id = ? ORDER BY updated_at DESC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    if (!accountId.isEmpty())
        bindStr(stmt, 1, accountId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        DraftRecord d;
        d.id = textCol(stmt, 0);
        d.accountId = textCol(stmt, 1);
        d.remoteDraftId = textCol(stmt, 2);
        d.identityId = textCol(stmt, 3);
        d.replyToMessageId = textCol(stmt, 4);
        d.threadRemoteId = textCol(stmt, 5);
        d.to = emailListFromJson(textCol(stmt, 6));
        d.cc = emailListFromJson(textCol(stmt, 7));
        d.bcc = emailListFromJson(textCol(stmt, 8));
        d.subject = textCol(stmt, 9);
        d.bodyHtml = textCol(stmt, 10);
        d.bodyText = textCol(stmt, 11);
        for (const auto &v : QJsonDocument::fromJson(textCol(stmt, 12).toUtf8()).array())
            d.attachmentPaths << v.toString();
        d.updatedAt = sqlite3_column_int64(stmt, 13);
        out << d;
    }
    sqlite3_finalize(stmt);
    return out;
}

bool DbStore::deleteDraft(const QString &draftId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM drafts WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, draftId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::enqueueOutboxOp(const OutboxOpRecord &op) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = R"sql(
        INSERT INTO outbox_ops(id, account_id, op_type, target_ids_json, payload_json, status, error_text, attempts, created_at, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QString id = op.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : op.id;
    QJsonArray ids;
    for (const QString &t : op.targetIds)
        ids.append(t);
    bindStr(stmt, 1, id);
    bindStr(stmt, 2, op.accountId);
    bindStr(stmt, 3, op.opType);
    bindStr(stmt, 4, QString::fromUtf8(QJsonDocument(ids).toJson(QJsonDocument::Compact)));
    bindStr(stmt, 5, op.payloadJson);
    bindStr(stmt, 6, op.status.isEmpty() ? QString("pending") : op.status);
    bindStr(stmt, 7, op.errorText);
    sqlite3_bind_int(stmt, 8, op.attempts);
    sqlite3_bind_int64(stmt, 9, op.createdAt);
    sqlite3_bind_int64(stmt, 10, op.updatedAt);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QList<OutboxOpRecord> DbStore::pendingOutboxOps(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<OutboxOpRecord> out;
    if (!m_db)
        return out;
    const char *sql = accountId.isEmpty()
                          ? "SELECT id, account_id, op_type, target_ids_json, payload_json, status, error_text, attempts, created_at, updated_at "
                            "FROM outbox_ops WHERE status IN ('pending', 'queued') ORDER BY created_at ASC;"
                          : "SELECT id, account_id, op_type, target_ids_json, payload_json, status, error_text, attempts, created_at, updated_at "
                            "FROM outbox_ops WHERE account_id = ? AND status IN ('pending', 'queued') ORDER BY created_at ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    if (!accountId.isEmpty())
        bindStr(stmt, 1, accountId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        OutboxOpRecord op;
        op.id = textCol(stmt, 0);
        op.accountId = textCol(stmt, 1);
        op.opType = textCol(stmt, 2);
        for (const auto &v : QJsonDocument::fromJson(textCol(stmt, 3).toUtf8()).array())
            op.targetIds << v.toString();
        op.payloadJson = textCol(stmt, 4);
        op.status = textCol(stmt, 5);
        op.errorText = textCol(stmt, 6);
        op.attempts = sqlite3_column_int(stmt, 7);
        op.createdAt = sqlite3_column_int64(stmt, 8);
        op.updatedAt = sqlite3_column_int64(stmt, 9);
        out << op;
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<OutboxOpRecord> DbStore::failedOutboxOps() const {
    QMutexLocker lock(&m_mutex);
    QList<OutboxOpRecord> out;
    if (!m_db)
        return out;
    const char *sql = "SELECT id, account_id, op_type, target_ids_json, payload_json, status, error_text, attempts, created_at, updated_at "
                      "FROM outbox_ops WHERE status = 'failed' ORDER BY updated_at DESC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        OutboxOpRecord op;
        op.id = textCol(stmt, 0);
        op.accountId = textCol(stmt, 1);
        op.opType = textCol(stmt, 2);
        for (const auto &v : QJsonDocument::fromJson(textCol(stmt, 3).toUtf8()).array())
            op.targetIds << v.toString();
        op.payloadJson = textCol(stmt, 4);
        op.status = textCol(stmt, 5);
        op.errorText = textCol(stmt, 6);
        op.attempts = sqlite3_column_int(stmt, 7);
        op.createdAt = sqlite3_column_int64(stmt, 8);
        op.updatedAt = sqlite3_column_int64(stmt, 9);
        out << op;
    }
    sqlite3_finalize(stmt);
    return out;
}

int DbStore::pendingOutboxCount() const {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM outbox_ops WHERE status IN ('pending','queued');", -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    int c = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        c = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return c;
}

bool DbStore::markOutboxOpDone(const QString &opId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM outbox_ops WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, opId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::markOutboxOpQueued(const QString &opId, const QString &errorText) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE outbox_ops SET status = 'queued', error_text = ?, attempts = attempts + 1, updated_at = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, errorText);
    sqlite3_bind_int64(stmt, 2, QDateTime::currentMSecsSinceEpoch());
    bindStr(stmt, 3, opId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::markOutboxOpFailed(const QString &opId, const QString &errorText) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE outbox_ops SET status = 'failed', error_text = ?, attempts = attempts + 1, updated_at = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, errorText);
    sqlite3_bind_int64(stmt, 2, QDateTime::currentMSecsSinceEpoch());
    bindStr(stmt, 3, opId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::dismissFailedOutboxOp(const QString &opId) {
    return markOutboxOpDone(opId);
}

QString DbStore::syncCursor(const QString &accountId, const QString &scope) const {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return {};
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT cursor FROM sync_state WHERE account_id = ? AND scope = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return {};
    bindStr(stmt, 1, accountId);
    bindStr(stmt, 2, scope);
    QString cursor;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        cursor = textCol(stmt, 0);
    sqlite3_finalize(stmt);
    return cursor;
}

bool DbStore::setSyncCursor(const QString &accountId, const QString &scope, const QString &cursor) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = R"sql(
        INSERT INTO sync_state(account_id, scope, cursor, updated_at)
        VALUES (?, ?, ?, ?)
        ON CONFLICT(account_id, scope) DO UPDATE SET
            cursor = excluded.cursor,
            updated_at = excluded.updated_at;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, accountId);
    bindStr(stmt, 2, scope);
    bindStr(stmt, 3, cursor);
    sqlite3_bind_int64(stmt, 4, QDateTime::currentMSecsSinceEpoch());
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QString DbStore::setting(const QString &key, const QString &defaultValue) const {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return defaultValue;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT value FROM settings WHERE key = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return defaultValue;
    bindStr(stmt, 1, key);
    QString val = defaultValue;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        val = textCol(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

bool DbStore::setSetting(const QString &key, const QString &value) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "INSERT INTO settings(key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, key);
    bindStr(stmt, 2, value);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QList<CorrespondentRecord> DbStore::searchCorrespondents(const QString &query, int limit) const {
    QMutexLocker lock(&m_mutex);
    QList<CorrespondentRecord> out;
    if (!m_db)
        return out;
    const QString q = query.trimmed().toLower();
    QSet<QString> seen;

    auto maybeAdd = [&](const QString &name, const QString &email) {
        const QString em = email.trimmed();
        if (em.isEmpty())
            return;
        const QString key = em.toLower();
        if (seen.contains(key))
            return;
        if (!q.isEmpty() && !key.contains(q) && !name.toLower().contains(q))
            return;
        seen.insert(key);
        out << CorrespondentRecord{name.trimmed(), em};
    };

    const char *msgSql = "SELECT from_name, from_email, to_json, cc_json FROM messages "
                         "WHERE from_email != '' ORDER BY date_ms DESC LIMIT 400;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, msgSql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW && out.size() < limit) {
            maybeAdd(textCol(stmt, 0), textCol(stmt, 1));
            for (const auto &a : emailListFromJson(textCol(stmt, 2)))
                if (out.size() < limit)
                    maybeAdd(a.name, a.email);
            for (const auto &a : emailListFromJson(textCol(stmt, 3)))
                if (out.size() < limit)
                    maybeAdd(a.name, a.email);
        }
        sqlite3_finalize(stmt);
    }
    for (const auto &id : allIdentities()) {
        if (out.size() >= limit)
            break;
        maybeAdd(id.name, id.email);
    }
    return out;
}
