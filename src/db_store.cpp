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

QString attendeesToJson(const QList<EventAttendee> &list) {
    QJsonArray arr;
    for (const auto &a : list) {
        QJsonObject obj;
        obj["name"] = a.name;
        obj["email"] = a.email;
        obj["partStat"] = a.partStat;
        obj["role"] = a.role;
        arr.append(obj);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QList<EventAttendee> attendeesFromJson(const QString &json) {
    QList<EventAttendee> out;
    const auto arr = QJsonDocument::fromJson(json.toUtf8()).array();
    for (const auto &v : arr) {
        const auto obj = v.toObject();
        EventAttendee a;
        a.name = obj.value("name").toString();
        a.email = obj.value("email").toString();
        a.partStat = obj.value("partStat").toString("NEEDS-ACTION");
        a.role = obj.value("role").toString();
        if (!a.email.isEmpty() || !a.name.isEmpty())
            out << a;
    }
    return out;
}

QString contactFieldsToJson(const QList<ContactField> &list) {
    QJsonArray arr;
    for (const auto &f : list) {
        QJsonObject obj;
        obj["label"] = f.label;
        obj["value"] = f.value;
        obj["isPrimary"] = f.isPrimary;
        arr.append(obj);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QList<ContactField> contactFieldsFromJson(const QString &json) {
    QList<ContactField> out;
    const auto arr = QJsonDocument::fromJson(json.toUtf8()).array();
    for (const auto &v : arr) {
        const auto obj = v.toObject();
        ContactField f;
        f.label = obj.value("label").toString();
        f.value = obj.value("value").toString();
        f.isPrimary = obj.value("isPrimary").toBool(false);
        if (!f.value.isEmpty())
            out << f;
    }
    return out;
}

CalendarRecord readCalendarRow(sqlite3_stmt *stmt) {
    CalendarRecord rec;
    rec.id = textCol(stmt, 0);
    rec.accountId = textCol(stmt, 1);
    rec.remoteId = textCol(stmt, 2);
    rec.name = textCol(stmt, 3);
    rec.color = textCol(stmt, 4);
    rec.ctag = textCol(stmt, 5);
    rec.visible = sqlite3_column_int(stmt, 6) != 0;
    rec.readOnly = sqlite3_column_int(stmt, 7) != 0;
    rec.isDefault = sqlite3_column_int(stmt, 8) != 0;
    return rec;
}

CalendarEventRecord readEventRow(sqlite3_stmt *stmt) {
    CalendarEventRecord ev;
    ev.id = textCol(stmt, 0);
    ev.accountId = textCol(stmt, 1);
    ev.calendarId = textCol(stmt, 2);
    ev.remoteId = textCol(stmt, 3);
    ev.etag = textCol(stmt, 4);
    ev.uid = textCol(stmt, 5);
    ev.title = textCol(stmt, 6);
    ev.description = textCol(stmt, 7);
    ev.location = textCol(stmt, 8);
    ev.startMs = sqlite3_column_int64(stmt, 9);
    ev.endMs = sqlite3_column_int64(stmt, 10);
    ev.allDay = sqlite3_column_int(stmt, 11) != 0;
    ev.timezone = textCol(stmt, 12);
    ev.rrule = textCol(stmt, 13);
    ev.status = textCol(stmt, 14);
    ev.organizerName = textCol(stmt, 15);
    ev.organizerEmail = textCol(stmt, 16);
    ev.attendees = attendeesFromJson(textCol(stmt, 17));
    ev.rsvpStatus = textCol(stmt, 18);
    ev.reminderMinutes = sqlite3_column_int(stmt, 19);
    ev.rawIcs = textCol(stmt, 20);
    return ev;
}

AddressBookRecord readAddressBookRow(sqlite3_stmt *stmt) {
    AddressBookRecord ab;
    ab.id = textCol(stmt, 0);
    ab.accountId = textCol(stmt, 1);
    ab.remoteId = textCol(stmt, 2);
    ab.name = textCol(stmt, 3);
    ab.ctag = textCol(stmt, 4);
    ab.readOnly = sqlite3_column_int(stmt, 5) != 0;
    ab.isDefault = sqlite3_column_int(stmt, 6) != 0;
    return ab;
}

ContactRecord readContactRow(sqlite3_stmt *stmt) {
    ContactRecord c;
    c.id = textCol(stmt, 0);
    c.accountId = textCol(stmt, 1);
    c.addressBookId = textCol(stmt, 2);
    c.remoteId = textCol(stmt, 3);
    c.etag = textCol(stmt, 4);
    c.uid = textCol(stmt, 5);
    c.displayName = textCol(stmt, 6);
    c.givenName = textCol(stmt, 7);
    c.familyName = textCol(stmt, 8);
    const QString primEmail = textCol(stmt, 9);
    const QString primPhone = textCol(stmt, 10);
    c.emails = contactFieldsFromJson(textCol(stmt, 11));
    c.phones = contactFieldsFromJson(textCol(stmt, 12));
    if (c.emails.isEmpty() && !primEmail.isEmpty())
        c.emails << ContactField{{}, primEmail, true};
    if (c.phones.isEmpty() && !primPhone.isEmpty())
        c.phones << ContactField{{}, primPhone, true};
    c.organization = textCol(stmt, 13);
    c.title = textCol(stmt, 14);
    c.birthday = textCol(stmt, 15);
    c.notes = textCol(stmt, 16);
    c.photoDataUri = textCol(stmt, 17);
    c.rawVcard = textCol(stmt, 18);
    c.updatedAt = sqlite3_column_int64(stmt, 19);
    return c;
}

bool contactMatchesQuery(const ContactRecord &c, const QString &q) {
    if (q.isEmpty())
        return true;
    if (c.displayName.contains(q, Qt::CaseInsensitive)
        || c.givenName.contains(q, Qt::CaseInsensitive)
        || c.familyName.contains(q, Qt::CaseInsensitive)
        || c.organization.contains(q, Qt::CaseInsensitive)
        || c.title.contains(q, Qt::CaseInsensitive)
        || c.notes.contains(q, Qt::CaseInsensitive)) {
        return true;
    }
    for (const auto &f : c.emails) {
        if (f.value.contains(q, Qt::CaseInsensitive))
            return true;
    }
    for (const auto &f : c.phones) {
        if (f.value.contains(q, Qt::CaseInsensitive))
            return true;
    }
    return false;
}

QString contactSortKey(const ContactRecord &c) {
    QString k = c.displayName.trimmed();
    if (k.isEmpty())
        k = (c.givenName.trimmed() + " " + c.familyName.trimmed()).trimmed();
    if (k.isEmpty())
        k = c.primaryEmail();
    if (k.isEmpty())
        k = c.organization.trimmed();
    return k;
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

        CREATE TABLE IF NOT EXISTS calendars (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_id TEXT NOT NULL,
            name TEXT NOT NULL,
            color TEXT,
            ctag TEXT,
            visible INTEGER NOT NULL DEFAULT 1,
            read_only INTEGER NOT NULL DEFAULT 0,
            is_default INTEGER NOT NULL DEFAULT 0,
            UNIQUE(account_id, remote_id)
        );

        CREATE TABLE IF NOT EXISTS calendar_events (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            calendar_id TEXT NOT NULL REFERENCES calendars(id) ON DELETE CASCADE,
            remote_id TEXT,
            etag TEXT,
            uid TEXT NOT NULL,
            title TEXT,
            description TEXT,
            location TEXT,
            start_ms INTEGER NOT NULL,
            end_ms INTEGER NOT NULL,
            all_day INTEGER NOT NULL DEFAULT 0,
            timezone TEXT,
            rrule TEXT,
            status TEXT,
            organizer_name TEXT,
            organizer_email TEXT,
            attendees_json TEXT,
            rsvp_status TEXT,
            reminder_minutes INTEGER NOT NULL DEFAULT -1,
            raw_ics TEXT,
            UNIQUE(calendar_id, uid)
        );

        CREATE INDEX IF NOT EXISTS idx_cal_events_range ON calendar_events(calendar_id, start_ms, end_ms);
        CREATE INDEX IF NOT EXISTS idx_cal_events_uid ON calendar_events(uid);

        CREATE TABLE IF NOT EXISTS address_books (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            remote_id TEXT NOT NULL,
            name TEXT NOT NULL,
            ctag TEXT,
            read_only INTEGER NOT NULL DEFAULT 0,
            is_default INTEGER NOT NULL DEFAULT 0,
            UNIQUE(account_id, remote_id)
        );

        CREATE TABLE IF NOT EXISTS contacts (
            id TEXT PRIMARY KEY,
            account_id TEXT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
            address_book_id TEXT NOT NULL REFERENCES address_books(id) ON DELETE CASCADE,
            remote_id TEXT,
            etag TEXT,
            uid TEXT NOT NULL,
            display_name TEXT,
            given_name TEXT,
            family_name TEXT,
            primary_email TEXT,
            primary_phone TEXT,
            emails_json TEXT,
            phones_json TEXT,
            organization TEXT,
            title TEXT,
            birthday TEXT,
            notes TEXT,
            photo_data_uri TEXT,
            raw_vcf TEXT,
            updated_at INTEGER NOT NULL DEFAULT 0,
            UNIQUE(address_book_id, uid)
        );

        CREATE INDEX IF NOT EXISTS idx_contacts_book ON contacts(address_book_id, display_name);
        CREATE INDEX IF NOT EXISTS idx_contacts_email ON contacts(primary_email);

        CREATE TABLE IF NOT EXISTS remote_image_allowlist (
            kind TEXT NOT NULL,
            value TEXT NOT NULL,
            created_at INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (kind, value)
        );

        CREATE TABLE IF NOT EXISTS scam_assessments (
            message_id TEXT PRIMARY KEY REFERENCES messages(id) ON DELETE CASCADE,
            thread_id TEXT NOT NULL,
            account_id TEXT NOT NULL,
            risk_level TEXT NOT NULL DEFAULT 'safe',
            score INTEGER NOT NULL DEFAULT 0,
            reasons_json TEXT,
            ai_verdict TEXT,
            ai_summary TEXT,
            ai_provider TEXT,
            user_verdict TEXT,
            checked_at INTEGER NOT NULL DEFAULT 0
        );

        CREATE INDEX IF NOT EXISTS idx_scam_thread ON scam_assessments(thread_id);
        CREATE INDEX IF NOT EXISTS idx_scam_risk ON scam_assessments(risk_level, checked_at DESC);

        CREATE TABLE IF NOT EXISTS scam_trusted_senders (
            sender_email TEXT PRIMARY KEY,
            created_at INTEGER NOT NULL DEFAULT 0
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

        PRAGMA user_version = 2;
    )sql";
    if (!exec(QString::fromUtf8(schema), errorOut))
        return false;

    // Idempotent column migrations for existing databases.
    QSet<QString> msgCols;
    sqlite3_stmt *pragmaStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "PRAGMA table_info(messages);", -1, &pragmaStmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(pragmaStmt) == SQLITE_ROW)
            msgCols.insert(textCol(pragmaStmt, 1));
        sqlite3_finalize(pragmaStmt);
    }
    if (!msgCols.contains(QStringLiteral("reply_to_email")))
        exec(QStringLiteral("ALTER TABLE messages ADD COLUMN reply_to_email TEXT DEFAULT '';"));
    if (!msgCols.contains(QStringLiteral("return_path")))
        exec(QStringLiteral("ALTER TABLE messages ADD COLUMN return_path TEXT DEFAULT '';"));
    if (!msgCols.contains(QStringLiteral("auth_results")))
        exec(QStringLiteral("ALTER TABLE messages ADD COLUMN auth_results TEXT DEFAULT '';"));
    return true;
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

QString DbStore::accountDisplayEmail(const AccountRecord &acc) const {
    if (m_db && !acc.id.isEmpty()) {
        for (const IdentityRecord &id : identities(acc.id)) {
            const QString em = id.email.trimmed();
            if (id.isDefault && !em.isEmpty() && em.contains('@') && !em.contains('*'))
                return em;
        }
    }
    if (!acc.extraJson.isEmpty()) {
        const QJsonObject extra = QJsonDocument::fromJson(acc.extraJson.toUtf8()).object();
        const QString davUser = extra.value(QStringLiteral("davUsername")).toString().trimmed();
        if (!davUser.isEmpty() && davUser.contains('@') && !davUser.contains('*'))
            return davUser;
    }
    return acc.email.trimmed();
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
                             in_reply_to, references_hdr, reply_to_email, return_path, auth_results,
                             from_name, from_email, to_json, cc_json, bcc_json,
                             to_text, subject, snippet, body_text, body_html, date_ms, is_read, is_starred,
                             is_draft, has_attachments, has_remote_images, size_bytes)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_id) DO UPDATE SET
            thread_id = excluded.thread_id,
            remote_thread_id = excluded.remote_thread_id,
            rfc_message_id = CASE WHEN excluded.rfc_message_id != '' THEN excluded.rfc_message_id ELSE messages.rfc_message_id END,
            in_reply_to = CASE WHEN excluded.in_reply_to != '' THEN excluded.in_reply_to ELSE messages.in_reply_to END,
            references_hdr = CASE WHEN excluded.references_hdr != '' THEN excluded.references_hdr ELSE messages.references_hdr END,
            reply_to_email = CASE WHEN excluded.reply_to_email != '' THEN excluded.reply_to_email ELSE messages.reply_to_email END,
            return_path = CASE WHEN excluded.return_path != '' THEN excluded.return_path ELSE messages.return_path END,
            auth_results = CASE WHEN excluded.auth_results != '' THEN excluded.auth_results ELSE messages.auth_results END,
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
        bindStr(msgStmt, 9, msg.replyToEmail);
        bindStr(msgStmt, 10, msg.returnPath);
        bindStr(msgStmt, 11, msg.authResults);
        bindStr(msgStmt, 12, msg.fromName);
        bindStr(msgStmt, 13, msg.fromEmail);
        bindStr(msgStmt, 14, emailListToJson(msg.to));
        bindStr(msgStmt, 15, emailListToJson(msg.cc));
        bindStr(msgStmt, 16, emailListToJson(msg.bcc));
        bindStr(msgStmt, 17, toText);
        bindStr(msgStmt, 18, msg.subject);
        bindStr(msgStmt, 19, msg.snippet);
        bindStr(msgStmt, 20, msg.bodyText);
        bindStr(msgStmt, 21, msg.bodyHtml);
        sqlite3_bind_int64(msgStmt, 22, msg.dateMs);
        sqlite3_bind_int(msgStmt, 23, msg.isRead ? 1 : 0);
        sqlite3_bind_int(msgStmt, 24, msg.isStarred ? 1 : 0);
        sqlite3_bind_int(msgStmt, 25, msg.isDraft ? 1 : 0);
        sqlite3_bind_int(msgStmt, 26, (msg.hasAttachments || !msg.attachments.isEmpty()) ? 1 : 0);
        sqlite3_bind_int(msgStmt, 27, msg.hasRemoteImages ? 1 : 0);
        sqlite3_bind_int64(msgStmt, 28, msg.sizeBytes);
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
               t.participants_json, t.last_message_at, t.message_count, t.unread_count, t.is_starred, t.has_attachments,
               EXISTS (SELECT 1 FROM messages m LEFT JOIN message_mailboxes mm ON mm.message_id = m.id
                       LEFT JOIN mailboxes mb ON mb.id = mm.mailbox_id
                       WHERE m.thread_id = t.id AND (m.is_draft = 1 OR mb.role = 'drafts')) AS has_draft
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
        tr.hasDraft = sqlite3_column_int(stmt, 13) != 0;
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
               t.participants_json, t.last_message_at, t.message_count, t.unread_count, t.is_starred, t.has_attachments,
               EXISTS (SELECT 1 FROM messages m LEFT JOIN message_mailboxes mm ON mm.message_id = m.id
                       LEFT JOIN mailboxes mb ON mb.id = mm.mailbox_id
                       WHERE m.thread_id = t.id AND (m.is_draft = 1 OR mb.role = 'drafts')) AS has_draft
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
        tr.hasDraft = sqlite3_column_int(stmt, 13) != 0;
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
               has_attachments, has_remote_images, size_bytes,
               COALESCE(reply_to_email, ''), COALESCE(return_path, ''), COALESCE(auth_results, '')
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
        m.replyToEmail = textCol(stmt, 24);
        m.returnPath = textCol(stmt, 25);
        m.authResults = textCol(stmt, 26);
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
               has_attachments, has_remote_images, size_bytes,
               COALESCE(reply_to_email, ''), COALESCE(return_path, ''), COALESCE(auth_results, '')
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
        m.replyToEmail = textCol(stmt, 24);
        m.returnPath = textCol(stmt, 25);
        m.authResults = textCol(stmt, 26);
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

bool DbStore::applyLocalThreadMutationLocked(const QString &threadId, const QString &opType,
                                             const QString &labelRemoteId,
                                             QString *affectedAccountOut,
                                             QHash<QString, int> *unreadDeltasOut) {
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
    if (affectedAccountOut)
        *affectedAccountOut = tr.accountId;

    if (unreadDeltasOut) {
        auto addDelta = [&](const QString &mbId, int delta) {
            if (!mbId.isEmpty() && delta != 0)
                (*unreadDeltasOut)[mbId] += delta;
        };
        if (opType == "mark_read") {
            for (const auto &m : msgs)
                if (!m.isRead)
                    for (const auto &lb : m.labels)
                        addDelta(lb.id, -1);
        } else if (opType == "mark_unread") {
            for (const auto &m : msgs)
                if (m.isRead)
                    for (const auto &lb : m.labels)
                        addDelta(lb.id, 1);
        } else if (opType == "archive") {
            for (const auto &m : msgs)
                if (!m.isRead)
                    addDelta(inboxMb.id, -1);
        } else if (opType == "purge") {
            for (const auto &m : msgs)
                if (!m.isRead)
                    for (const auto &lb : m.labels)
                        addDelta(lb.id, -1);
        } else if (opType == "trash" || opType == "spam") {
            const MailboxRecord &dest = (opType == "trash") ? trashMb : junkMb;
            if (!dest.id.isEmpty()) {
                for (const auto &m : msgs) {
                    if (!m.isRead) {
                        for (const auto &lb : m.labels)
                            addDelta(lb.id, -1);
                        addDelta(dest.id, 1);
                    }
                }
            }
        } else if (opType == "untrash") {
            if (!trashMb.id.isEmpty()) {
                for (const auto &m : msgs) {
                    if (!m.isRead) {
                        addDelta(trashMb.id, -1);
                        addDelta(inboxMb.id, 1);
                    }
                }
            }
        }
    }
    return true;
}

void DbStore::applyMailboxUnreadDeltasLocked(const QString &accountId, const QHash<QString, int> &unreadDeltas) {
    if (!m_db || accountId.isEmpty())
        return;
    const AccountRecord acc = account(accountId);
    if (acc.provider == "gmail_imap" || accountId.startsWith("demo_")) {
        recalculateMailboxCounts(accountId);
        return;
    }
    for (auto it = unreadDeltas.constBegin(); it != unreadDeltas.constEnd(); ++it) {
        const QString &mbId = it.key();
        const int delta = it.value();
        if (mbId.isEmpty() || delta == 0)
            continue;
        sqlite3_stmt *adj = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE mailboxes SET unread_count = MAX(0, unread_count + ?) WHERE id = ?;", -1, &adj, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(adj, 1, delta);
            bindStr(adj, 2, mbId);
            sqlite3_step(adj);
            sqlite3_finalize(adj);
        }
    }
}

bool DbStore::applyLocalThreadMutation(const QString &threadId, const QString &opType, const QString &labelRemoteId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    if (!exec("BEGIN IMMEDIATE;"))
        return false;
    QString accountId;
    QHash<QString, int> unreadDeltas;
    if (!applyLocalThreadMutationLocked(threadId, opType, labelRemoteId, &accountId, &unreadDeltas)) {
        exec("ROLLBACK;");
        return false;
    }
    applyMailboxUnreadDeltasLocked(accountId, unreadDeltas);
    if (!exec("COMMIT;")) {
        exec("ROLLBACK;");
        return false;
    }
    return true;
}

bool DbStore::applyLocalThreadsMutation(const QStringList &threadIds, const QString &opType, const QString &labelRemoteId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    QStringList uniqueIds;
    uniqueIds.reserve(threadIds.size());
    QSet<QString> seen;
    for (const QString &tid : threadIds) {
        if (!tid.isEmpty() && !seen.contains(tid)) {
            seen.insert(tid);
            uniqueIds << tid;
        }
    }
    if (uniqueIds.isEmpty())
        return true;

    if (!exec("BEGIN IMMEDIATE;"))
        return false;

    bool allOk = true;
    QStringList accountOrder;
    QHash<QString, QHash<QString, int>> deltasByAccount;
    for (const QString &tid : uniqueIds) {
        QString accId;
        QHash<QString, int> deltas;
        if (!applyLocalThreadMutationLocked(tid, opType, labelRemoteId, &accId, &deltas)) {
            allOk = false;
            continue;
        }
        if (!accId.isEmpty()) {
            if (!deltasByAccount.contains(accId))
                accountOrder << accId;
            auto &accDeltas = deltasByAccount[accId];
            for (auto it = deltas.constBegin(); it != deltas.constEnd(); ++it)
                accDeltas[it.key()] += it.value();
        }
    }

    for (const QString &accId : accountOrder)
        applyMailboxUnreadDeltasLocked(accId, deltasByAccount.value(accId));

    if (!exec("COMMIT;")) {
        exec("ROLLBACK;");
        return false;
    }
    return allOk;
}

bool DbStore::markMailboxAllRead(const QString &mailboxId, int *affectedLocalMessagesOut) {
    QMutexLocker lock(&m_mutex);
    if (affectedLocalMessagesOut)
        *affectedLocalMessagesOut = 0;
    if (!m_db || mailboxId.isEmpty())
        return false;

    const MailboxRecord targetMb = mailbox(mailboxId);
    if (targetMb.id.isEmpty())
        return false;
    const AccountRecord acc = account(targetMb.accountId);
    const bool isLocalCountAccount = (acc.provider == "gmail_imap" || targetMb.accountId.startsWith("demo_"));

    if (!exec("BEGIN IMMEDIATE;"))
        return false;

    QSet<QString> affectedThreads;
    int affectedMessages = 0;
    {
        const char *qSql = "SELECT DISTINCT m.id, m.thread_id "
                           "FROM messages m "
                           "JOIN message_mailboxes mm ON mm.message_id = m.id "
                           "WHERE mm.mailbox_id = ? AND m.is_read = 0;";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, qSql, -1, &stmt, nullptr) != SQLITE_OK) {
            exec("ROLLBACK;");
            return false;
        }
        bindStr(stmt, 1, mailboxId);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            ++affectedMessages;
            const QString tid = textCol(stmt, 1);
            if (!tid.isEmpty())
                affectedThreads.insert(tid);
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK;");
            return false;
        }
    }

    QList<QPair<QString, int>> otherMailboxDeltas;
    if (!isLocalCountAccount && affectedMessages > 0) {
        const char *otherSql = "SELECT mm2.mailbox_id, COUNT(DISTINCT mm2.message_id) "
                               "FROM message_mailboxes mm1 "
                               "JOIN messages m ON m.id = mm1.message_id "
                               "JOIN message_mailboxes mm2 ON mm2.message_id = mm1.message_id "
                               "WHERE mm1.mailbox_id = ? AND m.is_read = 0 AND mm2.mailbox_id != ? "
                               "GROUP BY mm2.mailbox_id;";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, otherSql, -1, &stmt, nullptr) != SQLITE_OK) {
            exec("ROLLBACK;");
            return false;
        }
        bindStr(stmt, 1, mailboxId);
        bindStr(stmt, 2, mailboxId);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const QString otherMbId = textCol(stmt, 0);
            const int delta = sqlite3_column_int(stmt, 1);
            if (!otherMbId.isEmpty() && delta > 0)
                otherMailboxDeltas.append({otherMbId, delta});
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK;");
            return false;
        }
    }

    {
        const char *updSql = "UPDATE messages SET is_read = 1 "
                             "WHERE is_read = 0 "
                             "AND id IN (SELECT message_id FROM message_mailboxes WHERE mailbox_id = ?);";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, updSql, -1, &stmt, nullptr) != SQLITE_OK) {
            exec("ROLLBACK;");
            return false;
        }
        bindStr(stmt, 1, mailboxId);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK;");
            return false;
        }
    }

    for (const QString &tid : affectedThreads)
        recalculateThreadRollup(tid);

    if (isLocalCountAccount) {
        recalculateMailboxCounts(targetMb.accountId);
    } else {
        sqlite3_stmt *zeroStmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE mailboxes SET unread_count = 0 WHERE id = ?;", -1, &zeroStmt, nullptr) != SQLITE_OK) {
            exec("ROLLBACK;");
            return false;
        }
        bindStr(zeroStmt, 1, mailboxId);
        const int rcZero = sqlite3_step(zeroStmt);
        sqlite3_finalize(zeroStmt);
        if (rcZero != SQLITE_DONE) {
            exec("ROLLBACK;");
            return false;
        }

        for (const auto &pair : otherMailboxDeltas) {
            sqlite3_stmt *adjStmt = nullptr;
            if (sqlite3_prepare_v2(m_db, "UPDATE mailboxes SET unread_count = MAX(0, unread_count - ?) WHERE id = ?;", -1, &adjStmt, nullptr) != SQLITE_OK) {
                exec("ROLLBACK;");
                return false;
            }
            sqlite3_bind_int(adjStmt, 1, pair.second);
            bindStr(adjStmt, 2, pair.first);
            const int rcAdj = sqlite3_step(adjStmt);
            sqlite3_finalize(adjStmt);
            if (rcAdj != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false;
            }
        }
    }

    if (!exec("COMMIT;")) {
        exec("ROLLBACK;");
        return false;
    }
    if (affectedLocalMessagesOut)
        *affectedLocalMessagesOut = affectedMessages;
    return true;
}

QStringList DbStore::unreadThreadIdsInScope(const QString &scope) const {
    QStringList ids;
    for (const auto &tr : queryThreads(scope, "unread", {}, 5000, 0))
        ids << tr.id;
    return ids;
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
    std::function<void()> cb;
    bool ok = false;
    {
        QMutexLocker lock(&m_mutex);
        if (!m_db)
            return false;
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "INSERT INTO settings(key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        bindStr(stmt, 1, key);
        bindStr(stmt, 2, value);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (ok && syncablePreferenceKeys().contains(key))
            cb = m_syncMutationCb;
    }
    if (cb)
        cb();
    return ok;
}

bool DbStore::allowRemoteImages(const QString &kind, const QString &value) {
    std::function<void()> cb;
    bool ok = false;
    {
        QMutexLocker lock(&m_mutex);
        if (!m_db)
            return false;
        const QString k = kind.trimmed();
        const QString v = (k == QLatin1String("sender")) ? value.trimmed().toLower() : value.trimmed();
        if (k.isEmpty() || v.isEmpty())
            return false;
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db,
                               "INSERT INTO remote_image_allowlist(kind, value, created_at) VALUES (?, ?, ?) "
                               "ON CONFLICT(kind, value) DO UPDATE SET created_at = excluded.created_at;",
                               -1, &stmt, nullptr)
            != SQLITE_OK) {
            return false;
        }
        bindStr(stmt, 1, k);
        bindStr(stmt, 2, v);
        sqlite3_bind_int64(stmt, 3, QDateTime::currentMSecsSinceEpoch());
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (ok && (k == QLatin1String("sender") || k == QLatin1String("thread")))
            cb = m_syncMutationCb;
    }
    if (cb)
        cb();
    return ok;
}

bool DbStore::disallowRemoteImages(const QString &kind, const QString &value) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    const QString k = kind.trimmed();
    const QString v = (k == QLatin1String("sender")) ? value.trimmed().toLower() : value.trimmed();
    if (k.isEmpty() || v.isEmpty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM remote_image_allowlist WHERE kind = ? AND value = ?;", -1, &stmt, nullptr)
        != SQLITE_OK) {
        return false;
    }
    bindStr(stmt, 1, k);
    bindStr(stmt, 2, v);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QSet<QString> DbStore::allowedRemoteImages(const QString &kind) const {
    QMutexLocker lock(&m_mutex);
    QSet<QString> out;
    if (!m_db)
        return out;
    const QString k = kind.trimmed();
    if (k.isEmpty())
        return out;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT value FROM remote_image_allowlist WHERE kind = ?;", -1, &stmt, nullptr)
        != SQLITE_OK) {
        return out;
    }
    bindStr(stmt, 1, k);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const QString val = textCol(stmt, 0);
        if (!val.isEmpty())
            out.insert(val);
    }
    sqlite3_finalize(stmt);
    return out;
}

QList<CorrespondentRecord> DbStore::searchCorrespondents(const QString &query, int limit) const {
    QMutexLocker lock(&m_mutex);
    QList<CorrespondentRecord> out;
    if (!m_db || limit <= 0)
        return out;
    const QString q = query.trimmed().toLower();
    QSet<QString> seen;

    auto maybeAdd = [&](const QString &name, const QString &email) {
        if (out.size() >= limit)
            return;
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

    const char *contactSql = "SELECT display_name, given_name, family_name, primary_email, emails_json "
                             "FROM contacts ORDER BY LOWER(COALESCE(NULLIF(display_name, ''), primary_email)) ASC;";
    sqlite3_stmt *cStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, contactSql, -1, &cStmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(cStmt) == SQLITE_ROW && out.size() < limit) {
            QString name = textCol(cStmt, 0).trimmed();
            if (name.isEmpty())
                name = (textCol(cStmt, 1).trimmed() + " " + textCol(cStmt, 2).trimmed()).trimmed();
            maybeAdd(name, textCol(cStmt, 3));
            for (const auto &f : contactFieldsFromJson(textCol(cStmt, 4))) {
                if (out.size() >= limit)
                    break;
                maybeAdd(name, f.value);
            }
        }
        sqlite3_finalize(cStmt);
    }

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

bool DbStore::upsertCalendars(const QString &accountId, const QList<CalendarRecord> &calendars, bool pruneMissing) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    QSet<QString> keepRemoteIds;
    const char *sql = R"sql(
        INSERT INTO calendars(id, account_id, remote_id, name, color, ctag, visible, read_only, is_default)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_id) DO UPDATE SET
            name = excluded.name,
            color = excluded.color,
            ctag = excluded.ctag,
            read_only = excluded.read_only,
            is_default = excluded.is_default;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        exec("ROLLBACK;");
        return false;
    }
    for (const auto &cal : calendars) {
        const QString remoteId = cal.remoteId.trimmed().isEmpty()
                                     ? (cal.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : cal.id)
                                     : cal.remoteId;
        const QString id = cal.id.isEmpty() ? QString("%1::cal::%2").arg(accountId, remoteId) : cal.id;
        keepRemoteIds.insert(remoteId);
        sqlite3_reset(stmt);
        bindStr(stmt, 1, id);
        bindStr(stmt, 2, accountId);
        bindStr(stmt, 3, remoteId);
        bindStr(stmt, 4, cal.name);
        bindStr(stmt, 5, cal.color);
        bindStr(stmt, 6, cal.ctag);
        sqlite3_bind_int(stmt, 7, cal.visible ? 1 : 0);
        sqlite3_bind_int(stmt, 8, cal.readOnly ? 1 : 0);
        sqlite3_bind_int(stmt, 9, cal.isDefault ? 1 : 0);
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
        if (sqlite3_prepare_v2(m_db, "SELECT remote_id FROM calendars WHERE account_id = ?;", -1, &sel, nullptr) == SQLITE_OK) {
            bindStr(sel, 1, accountId);
            while (sqlite3_step(sel) == SQLITE_ROW)
                existingRemote << textCol(sel, 0);
            sqlite3_finalize(sel);
        }
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM calendars WHERE account_id = ? AND remote_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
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

QList<CalendarRecord> DbStore::calendars(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<CalendarRecord> out;
    if (!m_db)
        return out;
    const char *sql = accountId.isEmpty()
                          ? "SELECT c.id, c.account_id, c.remote_id, c.name, c.color, c.ctag, c.visible, c.read_only, c.is_default "
                            "FROM calendars c LEFT JOIN accounts a ON a.id = c.account_id "
                            "ORDER BY COALESCE(a.sort_order, 0) ASC, c.is_default DESC, LOWER(c.name) ASC;"
                          : "SELECT id, account_id, remote_id, name, color, ctag, visible, read_only, is_default "
                            "FROM calendars WHERE account_id = ? ORDER BY is_default DESC, LOWER(name) ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    if (!accountId.isEmpty())
        bindStr(stmt, 1, accountId);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out << readCalendarRow(stmt);
    sqlite3_finalize(stmt);
    return out;
}

CalendarRecord DbStore::calendar(const QString &calendarId) const {
    QMutexLocker lock(&m_mutex);
    CalendarRecord rec;
    if (!m_db || calendarId.isEmpty())
        return rec;
    const char *sql = "SELECT id, account_id, remote_id, name, color, ctag, visible, read_only, is_default "
                      "FROM calendars WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return rec;
    bindStr(stmt, 1, calendarId);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        rec = readCalendarRow(stmt);
    sqlite3_finalize(stmt);
    return rec;
}

bool DbStore::setCalendarVisible(const QString &calendarId, bool visible) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE calendars SET visible = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int(stmt, 1, visible ? 1 : 0);
    bindStr(stmt, 2, calendarId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::upsertCalendarEvents(const QString &accountId, const QString &calendarId,
                                   const QList<CalendarEventRecord> &events, bool pruneMissing) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");

    const char *selUidSql = "SELECT id FROM calendar_events WHERE calendar_id = ? AND uid = ?;";
    const char *selIdSql = "SELECT id FROM calendar_events WHERE id = ?;";
    const char *insSql = R"sql(
        INSERT INTO calendar_events(
            id, account_id, calendar_id, remote_id, etag, uid, title, description, location,
            start_ms, end_ms, all_day, timezone, rrule, status, organizer_name, organizer_email,
            attendees_json, rsvp_status, reminder_minutes, raw_ics
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    const char *updSql = R"sql(
        UPDATE calendar_events
        SET id = ?, account_id = ?, calendar_id = ?, remote_id = ?, etag = ?, uid = ?,
            title = ?, description = ?, location = ?, start_ms = ?, end_ms = ?, all_day = ?,
            timezone = ?, rrule = ?, status = ?, organizer_name = ?, organizer_email = ?,
            attendees_json = ?, rsvp_status = ?, reminder_minutes = ?, raw_ics = ?
        WHERE id = ?;
    )sql";

    sqlite3_stmt *selUid = nullptr;
    sqlite3_stmt *selId = nullptr;
    sqlite3_stmt *insStmt = nullptr;
    sqlite3_stmt *updStmt = nullptr;

    auto cleanup = [&] {
        if (selUid) sqlite3_finalize(selUid);
        if (selId) sqlite3_finalize(selId);
        if (insStmt) sqlite3_finalize(insStmt);
        if (updStmt) sqlite3_finalize(updStmt);
    };

    if (sqlite3_prepare_v2(m_db, selUidSql, -1, &selUid, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, selIdSql, -1, &selId, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, insSql, -1, &insStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, updSql, -1, &updStmt, nullptr) != SQLITE_OK) {
        cleanup();
        exec("ROLLBACK;");
        return false;
    }

    auto bindEventFields = [&](sqlite3_stmt *stmt, const QString &id, const QString &uid, const CalendarEventRecord &ev) {
        bindStr(stmt, 1, id);
        bindStr(stmt, 2, accountId);
        bindStr(stmt, 3, calendarId);
        bindStr(stmt, 4, ev.remoteId);
        bindStr(stmt, 5, ev.etag);
        bindStr(stmt, 6, uid);
        bindStr(stmt, 7, ev.title);
        bindStr(stmt, 8, ev.description);
        bindStr(stmt, 9, ev.location);
        sqlite3_bind_int64(stmt, 10, ev.startMs);
        sqlite3_bind_int64(stmt, 11, ev.endMs);
        sqlite3_bind_int(stmt, 12, ev.allDay ? 1 : 0);
        bindStr(stmt, 13, ev.timezone);
        bindStr(stmt, 14, ev.rrule);
        bindStr(stmt, 15, ev.status.isEmpty() ? QString("CONFIRMED") : ev.status);
        bindStr(stmt, 16, ev.organizerName);
        bindStr(stmt, 17, ev.organizerEmail);
        bindStr(stmt, 18, attendeesToJson(ev.attendees));
        bindStr(stmt, 19, ev.rsvpStatus);
        sqlite3_bind_int(stmt, 20, ev.reminderMinutes);
        bindStr(stmt, 21, ev.rawIcs);
    };

    QSet<QString> keepUids;
    for (const auto &ev : events) {
        QString uid = ev.uid.trimmed();
        if (uid.isEmpty()) {
            uid = !ev.remoteId.trimmed().isEmpty()
                      ? ev.remoteId.trimmed()
                      : (!ev.id.trimmed().isEmpty() ? ev.id.trimmed()
                                                    : QUuid::createUuid().toString(QUuid::WithoutBraces));
        }
        keepUids.insert(uid);

        QString existingIdByUid;
        sqlite3_reset(selUid);
        bindStr(selUid, 1, calendarId);
        bindStr(selUid, 2, uid);
        if (sqlite3_step(selUid) == SQLITE_ROW)
            existingIdByUid = textCol(selUid, 0);

        if (!existingIdByUid.isEmpty()) {
            QString targetId = ev.id.trimmed().isEmpty() ? existingIdByUid : ev.id.trimmed();
            if (targetId != existingIdByUid) {
                sqlite3_reset(selId);
                bindStr(selId, 1, targetId);
                if (sqlite3_step(selId) == SQLITE_ROW)
                    targetId = existingIdByUid;
            }
            sqlite3_reset(updStmt);
            bindEventFields(updStmt, targetId, uid, ev);
            bindStr(updStmt, 22, existingIdByUid);
            if (sqlite3_step(updStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
            continue;
        }

        const QString reqId = ev.id.trimmed();
        bool existsById = false;
        if (!reqId.isEmpty()) {
            sqlite3_reset(selId);
            bindStr(selId, 1, reqId);
            existsById = (sqlite3_step(selId) == SQLITE_ROW);
        }

        if (existsById) {
            sqlite3_reset(updStmt);
            bindEventFields(updStmt, reqId, uid, ev);
            bindStr(updStmt, 22, reqId);
            if (sqlite3_step(updStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
        } else {
            const QString id = !reqId.isEmpty()
                                   ? reqId
                                   : QString("%1::ev::%2").arg(calendarId, !ev.remoteId.trimmed().isEmpty() ? ev.remoteId.trimmed() : uid);
            sqlite3_reset(insStmt);
            bindEventFields(insStmt, id, uid, ev);
            if (sqlite3_step(insStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
        }
    }

    cleanup();

    if (pruneMissing) {
        QStringList existingUids;
        sqlite3_stmt *selAll = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT uid FROM calendar_events WHERE calendar_id = ?;", -1, &selAll, nullptr) == SQLITE_OK) {
            bindStr(selAll, 1, calendarId);
            while (sqlite3_step(selAll) == SQLITE_ROW)
                existingUids << textCol(selAll, 0);
            sqlite3_finalize(selAll);
        }
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM calendar_events WHERE calendar_id = ? AND uid = ?;", -1, &del, nullptr) == SQLITE_OK) {
            for (const QString &u : existingUids) {
                if (!keepUids.contains(u)) {
                    sqlite3_reset(del);
                    bindStr(del, 1, calendarId);
                    bindStr(del, 2, u);
                    sqlite3_step(del);
                }
            }
            sqlite3_finalize(del);
        }
    }

    return exec("COMMIT;");
}

QList<CalendarEventRecord> DbStore::calendarEvents(const QString &accountId, const QString &calendarId) const {
    QMutexLocker lock(&m_mutex);
    QList<CalendarEventRecord> out;
    if (!m_db)
        return out;

    QStringList clauses;
    QStringList binds;
    if (!accountId.isEmpty()) {
        clauses << "account_id = ?";
        binds << accountId;
    }
    if (!calendarId.isEmpty()) {
        clauses << "calendar_id = ?";
        binds << calendarId;
    }
    const QString whereSql = clauses.isEmpty() ? QString("1=1") : clauses.join(" AND ");
    const QString sql = QString(
        "SELECT id, account_id, calendar_id, remote_id, etag, uid, title, description, location, "
        "start_ms, end_ms, all_day, timezone, rrule, status, organizer_name, organizer_email, "
        "attendees_json, rsvp_status, reminder_minutes, raw_ics "
        "FROM calendar_events WHERE %1 ORDER BY start_ms ASC, end_ms ASC, title ASC;").arg(whereSql);

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    for (int i = 0; i < binds.size(); ++i)
        bindStr(stmt, i + 1, binds.at(i));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out << readEventRow(stmt);
    sqlite3_finalize(stmt);
    return out;
}

QList<CalendarEventRecord> DbStore::calendarEventsInRange(qint64 rangeStartMs, qint64 rangeEndMs,
                                                          bool onlyVisibleCalendars) const {
    QMutexLocker lock(&m_mutex);
    QList<CalendarEventRecord> out;
    if (!m_db)
        return out;

    const QString visClause = onlyVisibleCalendars ? QString("AND c.visible = 1 ") : QString();
    const QString sql = QString(R"sql(
        SELECT e.id, e.account_id, e.calendar_id, e.remote_id, e.etag, e.uid, e.title, e.description,
               e.location, e.start_ms, e.end_ms, e.all_day, e.timezone, e.rrule, e.status,
               e.organizer_name, e.organizer_email, e.attendees_json, e.rsvp_status, e.reminder_minutes, e.raw_ics
        FROM calendar_events e
        JOIN calendars c ON c.id = e.calendar_id
        WHERE ((e.end_ms > e.start_ms AND e.end_ms > ? AND e.start_ms <= ?)
               OR (e.end_ms <= e.start_ms AND e.start_ms >= ? AND e.start_ms <= ?)
               OR (COALESCE(e.rrule, '') != '' AND e.start_ms <= ?))
        %1
        ORDER BY e.start_ms ASC, e.end_ms ASC, e.title ASC;
    )sql").arg(visClause);

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int64(stmt, 1, rangeStartMs);
    sqlite3_bind_int64(stmt, 2, rangeEndMs);
    sqlite3_bind_int64(stmt, 3, rangeStartMs);
    sqlite3_bind_int64(stmt, 4, rangeEndMs);
    sqlite3_bind_int64(stmt, 5, rangeEndMs);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out << readEventRow(stmt);
    sqlite3_finalize(stmt);
    return out;
}

CalendarEventRecord DbStore::calendarEvent(const QString &eventId) const {
    QMutexLocker lock(&m_mutex);
    CalendarEventRecord ev;
    if (!m_db || eventId.isEmpty())
        return ev;
    const char *sql =
        "SELECT id, account_id, calendar_id, remote_id, etag, uid, title, description, location, "
        "start_ms, end_ms, all_day, timezone, rrule, status, organizer_name, organizer_email, "
        "attendees_json, rsvp_status, reminder_minutes, raw_ics "
        "FROM calendar_events WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return ev;
    bindStr(stmt, 1, eventId);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        ev = readEventRow(stmt);
    sqlite3_finalize(stmt);
    return ev;
}

CalendarEventRecord DbStore::calendarEventByUid(const QString &uid) const {
    QMutexLocker lock(&m_mutex);
    CalendarEventRecord ev;
    if (!m_db || uid.trimmed().isEmpty())
        return ev;
    const char *sql =
        "SELECT id, account_id, calendar_id, remote_id, etag, uid, title, description, location, "
        "start_ms, end_ms, all_day, timezone, rrule, status, organizer_name, organizer_email, "
        "attendees_json, rsvp_status, reminder_minutes, raw_ics "
        "FROM calendar_events WHERE uid = ? LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return ev;
    bindStr(stmt, 1, uid);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        ev = readEventRow(stmt);
    sqlite3_finalize(stmt);
    return ev;
}

bool DbStore::deleteCalendarEvent(const QString &eventId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM calendar_events WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, eventId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool DbStore::upsertAddressBooks(const QString &accountId, const QList<AddressBookRecord> &books, bool pruneMissing) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");
    QSet<QString> keepRemoteIds;
    const char *sql = R"sql(
        INSERT INTO address_books(id, account_id, remote_id, name, ctag, read_only, is_default)
        VALUES (?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(account_id, remote_id) DO UPDATE SET
            name = excluded.name,
            ctag = excluded.ctag,
            read_only = excluded.read_only,
            is_default = excluded.is_default;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        exec("ROLLBACK;");
        return false;
    }
    for (const auto &ab : books) {
        const QString remoteId = ab.remoteId.trimmed().isEmpty()
                                     ? (ab.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : ab.id)
                                     : ab.remoteId;
        const QString id = ab.id.isEmpty() ? QString("%1::ab::%2").arg(accountId, remoteId) : ab.id;
        keepRemoteIds.insert(remoteId);
        sqlite3_reset(stmt);
        bindStr(stmt, 1, id);
        bindStr(stmt, 2, accountId);
        bindStr(stmt, 3, remoteId);
        bindStr(stmt, 4, ab.name);
        bindStr(stmt, 5, ab.ctag);
        sqlite3_bind_int(stmt, 6, ab.readOnly ? 1 : 0);
        sqlite3_bind_int(stmt, 7, ab.isDefault ? 1 : 0);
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
        if (sqlite3_prepare_v2(m_db, "SELECT remote_id FROM address_books WHERE account_id = ?;", -1, &sel, nullptr) == SQLITE_OK) {
            bindStr(sel, 1, accountId);
            while (sqlite3_step(sel) == SQLITE_ROW)
                existingRemote << textCol(sel, 0);
            sqlite3_finalize(sel);
        }
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM address_books WHERE account_id = ? AND remote_id = ?;", -1, &del, nullptr) == SQLITE_OK) {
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

QList<AddressBookRecord> DbStore::addressBooks(const QString &accountId) const {
    QMutexLocker lock(&m_mutex);
    QList<AddressBookRecord> out;
    if (!m_db)
        return out;
    const char *sql = accountId.isEmpty()
                          ? "SELECT ab.id, ab.account_id, ab.remote_id, ab.name, ab.ctag, ab.read_only, ab.is_default "
                            "FROM address_books ab LEFT JOIN accounts a ON a.id = ab.account_id "
                            "ORDER BY COALESCE(a.sort_order, 0) ASC, ab.is_default DESC, LOWER(ab.name) ASC;"
                          : "SELECT id, account_id, remote_id, name, ctag, read_only, is_default "
                            "FROM address_books WHERE account_id = ? ORDER BY is_default DESC, LOWER(name) ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    if (!accountId.isEmpty())
        bindStr(stmt, 1, accountId);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out << readAddressBookRow(stmt);
    sqlite3_finalize(stmt);
    return out;
}

AddressBookRecord DbStore::addressBook(const QString &bookId) const {
    QMutexLocker lock(&m_mutex);
    AddressBookRecord ab;
    if (!m_db || bookId.isEmpty())
        return ab;
    const char *sql = "SELECT id, account_id, remote_id, name, ctag, read_only, is_default "
                      "FROM address_books WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return ab;
    bindStr(stmt, 1, bookId);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        ab = readAddressBookRow(stmt);
    sqlite3_finalize(stmt);
    return ab;
}

int DbStore::addressBookContactCount(const QString &bookId) const {
    QMutexLocker lock(&m_mutex);
    if (!m_db || bookId.isEmpty())
        return 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM contacts WHERE address_book_id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    bindStr(stmt, 1, bookId);
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

bool DbStore::upsertContacts(const QString &accountId, const QString &bookId,
                             const QList<ContactRecord> &contacts, bool pruneMissing) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    exec("BEGIN IMMEDIATE;");

    const char *selUidSql = "SELECT id FROM contacts WHERE address_book_id = ? AND uid = ?;";
    const char *selIdSql = "SELECT id FROM contacts WHERE id = ?;";
    const char *insSql = R"sql(
        INSERT INTO contacts(
            id, account_id, address_book_id, remote_id, etag, uid, display_name, given_name,
            family_name, primary_email, primary_phone, emails_json, phones_json, organization,
            title, birthday, notes, photo_data_uri, raw_vcf, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )sql";
    const char *updSql = R"sql(
        UPDATE contacts
        SET id = ?, account_id = ?, address_book_id = ?, remote_id = ?, etag = ?, uid = ?,
            display_name = ?, given_name = ?, family_name = ?, primary_email = ?, primary_phone = ?,
            emails_json = ?, phones_json = ?, organization = ?, title = ?, birthday = ?, notes = ?,
            photo_data_uri = ?, raw_vcf = ?, updated_at = ?
        WHERE id = ?;
    )sql";

    sqlite3_stmt *selUid = nullptr;
    sqlite3_stmt *selId = nullptr;
    sqlite3_stmt *insStmt = nullptr;
    sqlite3_stmt *updStmt = nullptr;

    auto cleanup = [&] {
        if (selUid) sqlite3_finalize(selUid);
        if (selId) sqlite3_finalize(selId);
        if (insStmt) sqlite3_finalize(insStmt);
        if (updStmt) sqlite3_finalize(updStmt);
    };

    if (sqlite3_prepare_v2(m_db, selUidSql, -1, &selUid, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, selIdSql, -1, &selId, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, insSql, -1, &insStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, updSql, -1, &updStmt, nullptr) != SQLITE_OK) {
        cleanup();
        exec("ROLLBACK;");
        return false;
    }

    auto bindContactFields = [&](sqlite3_stmt *stmt, const QString &id, const QString &uid, const ContactRecord &c) {
        bindStr(stmt, 1, id);
        bindStr(stmt, 2, accountId);
        bindStr(stmt, 3, bookId);
        bindStr(stmt, 4, c.remoteId);
        bindStr(stmt, 5, c.etag);
        bindStr(stmt, 6, uid);
        bindStr(stmt, 7, c.displayName);
        bindStr(stmt, 8, c.givenName);
        bindStr(stmt, 9, c.familyName);
        bindStr(stmt, 10, c.primaryEmail());
        bindStr(stmt, 11, c.primaryPhone());
        bindStr(stmt, 12, contactFieldsToJson(c.emails));
        bindStr(stmt, 13, contactFieldsToJson(c.phones));
        bindStr(stmt, 14, c.organization);
        bindStr(stmt, 15, c.title);
        bindStr(stmt, 16, c.birthday);
        bindStr(stmt, 17, c.notes);
        bindStr(stmt, 18, c.photoDataUri);
        bindStr(stmt, 19, c.rawVcard);
        sqlite3_bind_int64(stmt, 20, c.updatedAt);
    };

    QSet<QString> keepUids;
    for (const auto &c : contacts) {
        QString uid = c.uid.trimmed();
        if (uid.isEmpty()) {
            uid = !c.remoteId.trimmed().isEmpty()
                      ? c.remoteId.trimmed()
                      : (!c.id.trimmed().isEmpty() ? c.id.trimmed()
                                                   : QUuid::createUuid().toString(QUuid::WithoutBraces));
        }
        keepUids.insert(uid);

        QString existingIdByUid;
        sqlite3_reset(selUid);
        bindStr(selUid, 1, bookId);
        bindStr(selUid, 2, uid);
        if (sqlite3_step(selUid) == SQLITE_ROW)
            existingIdByUid = textCol(selUid, 0);

        if (!existingIdByUid.isEmpty()) {
            QString targetId = c.id.trimmed().isEmpty() ? existingIdByUid : c.id.trimmed();
            if (targetId != existingIdByUid) {
                sqlite3_reset(selId);
                bindStr(selId, 1, targetId);
                if (sqlite3_step(selId) == SQLITE_ROW)
                    targetId = existingIdByUid;
            }
            sqlite3_reset(updStmt);
            bindContactFields(updStmt, targetId, uid, c);
            bindStr(updStmt, 21, existingIdByUid);
            if (sqlite3_step(updStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
            continue;
        }

        const QString reqId = c.id.trimmed();
        bool existsById = false;
        if (!reqId.isEmpty()) {
            sqlite3_reset(selId);
            bindStr(selId, 1, reqId);
            existsById = (sqlite3_step(selId) == SQLITE_ROW);
        }

        if (existsById) {
            sqlite3_reset(updStmt);
            bindContactFields(updStmt, reqId, uid, c);
            bindStr(updStmt, 21, reqId);
            if (sqlite3_step(updStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
        } else {
            QString id = reqId;
            if (id.isEmpty()) {
                id = !c.remoteId.trimmed().isEmpty()
                         ? QString("%1::c::%2").arg(accountId, c.remoteId.trimmed())
                         : QString("%1::c::%2").arg(bookId, uid);
                sqlite3_reset(selId);
                bindStr(selId, 1, id);
                if (sqlite3_step(selId) == SQLITE_ROW)
                    id = QString("%1::c::%2").arg(bookId, uid);
            }
            sqlite3_reset(insStmt);
            bindContactFields(insStmt, id, uid, c);
            if (sqlite3_step(insStmt) != SQLITE_DONE) {
                cleanup();
                exec("ROLLBACK;");
                return false;
            }
        }
    }

    cleanup();

    if (pruneMissing) {
        QStringList existingUids;
        sqlite3_stmt *selAll = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT uid FROM contacts WHERE address_book_id = ?;", -1, &selAll, nullptr) == SQLITE_OK) {
            bindStr(selAll, 1, bookId);
            while (sqlite3_step(selAll) == SQLITE_ROW)
                existingUids << textCol(selAll, 0);
            sqlite3_finalize(selAll);
        }
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM contacts WHERE address_book_id = ? AND uid = ?;", -1, &del, nullptr) == SQLITE_OK) {
            for (const QString &u : existingUids) {
                if (!keepUids.contains(u)) {
                    sqlite3_reset(del);
                    bindStr(del, 1, bookId);
                    bindStr(del, 2, u);
                    sqlite3_step(del);
                }
            }
            sqlite3_finalize(del);
        }
    }

    return exec("COMMIT;");
}

QList<ContactRecord> DbStore::contacts(const QString &addressBookId, const QString &searchQuery) const {
    QMutexLocker lock(&m_mutex);
    QList<ContactRecord> out;
    if (!m_db)
        return out;

    const char *sql = addressBookId.isEmpty()
                          ? "SELECT id, account_id, address_book_id, remote_id, etag, uid, display_name, given_name, "
                            "family_name, primary_email, primary_phone, emails_json, phones_json, organization, "
                            "title, birthday, notes, photo_data_uri, raw_vcf, updated_at "
                            "FROM contacts;"
                          : "SELECT id, account_id, address_book_id, remote_id, etag, uid, display_name, given_name, "
                            "family_name, primary_email, primary_phone, emails_json, phones_json, organization, "
                            "title, birthday, notes, photo_data_uri, raw_vcf, updated_at "
                            "FROM contacts WHERE address_book_id = ?;";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    if (!addressBookId.isEmpty())
        bindStr(stmt, 1, addressBookId);

    const QString q = searchQuery.trimmed();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const ContactRecord c = readContactRow(stmt);
        if (contactMatchesQuery(c, q))
            out << c;
    }
    sqlite3_finalize(stmt);

    std::sort(out.begin(), out.end(), [](const ContactRecord &a, const ContactRecord &b) {
        const int cmp = QString::compare(contactSortKey(a), contactSortKey(b), Qt::CaseInsensitive);
        if (cmp != 0)
            return cmp < 0;
        return a.id < b.id;
    });
    return out;
}

ContactRecord DbStore::contact(const QString &contactId) const {
    QMutexLocker lock(&m_mutex);
    ContactRecord c;
    if (!m_db || contactId.isEmpty())
        return c;
    const char *sql =
        "SELECT id, account_id, address_book_id, remote_id, etag, uid, display_name, given_name, "
        "family_name, primary_email, primary_phone, emails_json, phones_json, organization, "
        "title, birthday, notes, photo_data_uri, raw_vcf, updated_at "
        "FROM contacts WHERE id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return c;
    bindStr(stmt, 1, contactId);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        c = readContactRow(stmt);
    sqlite3_finalize(stmt);
    return c;
}

bool DbStore::deleteContact(const QString &contactId) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM contacts WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, contactId);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

namespace {

ScamAssessmentRecord readScamAssessmentRow(sqlite3_stmt *stmt) {
    ScamAssessmentRecord rec;
    rec.messageId = textCol(stmt, 0);
    rec.threadId = textCol(stmt, 1);
    rec.accountId = textCol(stmt, 2);
    rec.riskLevel = textCol(stmt, 3);
    rec.score = sqlite3_column_int(stmt, 4);
    const QJsonArray arr = QJsonDocument::fromJson(textCol(stmt, 5).toUtf8()).array();
    for (const auto &v : arr) {
        const QString s = v.toString().trimmed();
        if (!s.isEmpty())
            rec.reasons << s;
    }
    rec.aiVerdict = textCol(stmt, 6);
    rec.aiSummary = textCol(stmt, 7);
    rec.aiProvider = textCol(stmt, 8);
    rec.userVerdict = textCol(stmt, 9);
    rec.checkedAt = sqlite3_column_int64(stmt, 10);
    return rec;
}

int riskSeverity(const QString &risk) {
    if (risk == QLatin1String("likely_scam"))
        return 2;
    if (risk == QLatin1String("suspicious"))
        return 1;
    return 0;
}

} // namespace

bool DbStore::upsertScamAssessment(const ScamAssessmentRecord &rec) {
    std::function<void()> cb;
    bool ok = false;
    {
        QMutexLocker lock(&m_mutex);
        if (!m_db || rec.messageId.isEmpty())
            return false;
        QJsonArray reasonsArr;
        for (const QString &r : rec.reasons)
            reasonsArr.append(r);
        const QString reasonsJson = QString::fromUtf8(QJsonDocument(reasonsArr).toJson(QJsonDocument::Compact));

        const char *sql = R"sql(
        INSERT INTO scam_assessments(message_id, thread_id, account_id, risk_level, score,
                                     reasons_json, ai_verdict, ai_summary, ai_provider, user_verdict, checked_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(message_id) DO UPDATE SET
            thread_id = excluded.thread_id,
            account_id = excluded.account_id,
            risk_level = excluded.risk_level,
            score = excluded.score,
            reasons_json = excluded.reasons_json,
            ai_verdict = CASE WHEN excluded.ai_verdict != '' THEN excluded.ai_verdict ELSE scam_assessments.ai_verdict END,
            ai_summary = CASE WHEN excluded.ai_summary != '' THEN excluded.ai_summary ELSE scam_assessments.ai_summary END,
            ai_provider = CASE WHEN excluded.ai_provider != '' THEN excluded.ai_provider ELSE scam_assessments.ai_provider END,
            user_verdict = CASE WHEN excluded.user_verdict != '' THEN excluded.user_verdict ELSE scam_assessments.user_verdict END,
            checked_at = excluded.checked_at;
    )sql";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        bindStr(stmt, 1, rec.messageId);
        bindStr(stmt, 2, rec.threadId);
        bindStr(stmt, 3, rec.accountId);
        bindStr(stmt, 4, rec.riskLevel.isEmpty() ? QStringLiteral("safe") : rec.riskLevel);
        sqlite3_bind_int(stmt, 5, rec.score);
        bindStr(stmt, 6, reasonsJson);
        bindStr(stmt, 7, rec.aiVerdict);
        bindStr(stmt, 8, rec.aiSummary);
        bindStr(stmt, 9, rec.aiProvider);
        bindStr(stmt, 10, rec.userVerdict);
        sqlite3_bind_int64(stmt, 11, rec.checkedAt > 0 ? rec.checkedAt : QDateTime::currentMSecsSinceEpoch());
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (ok && !rec.userVerdict.trimmed().isEmpty())
            cb = m_syncMutationCb;
    }
    if (cb)
        cb();
    return ok;
}

ScamAssessmentRecord DbStore::scamAssessment(const QString &messageId) const {
    QMutexLocker lock(&m_mutex);
    ScamAssessmentRecord rec;
    if (!m_db || messageId.isEmpty())
        return rec;
    const char *sql =
        "SELECT message_id, thread_id, account_id, risk_level, score, reasons_json, "
        "COALESCE(ai_verdict,''), COALESCE(ai_summary,''), COALESCE(ai_provider,''), "
        "COALESCE(user_verdict,''), checked_at "
        "FROM scam_assessments WHERE message_id = ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return rec;
    bindStr(stmt, 1, messageId);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        rec = readScamAssessmentRow(stmt);
    sqlite3_finalize(stmt);
    return rec;
}

ScamAssessmentRecord DbStore::threadScamAssessment(const QString &threadId) const {
    QMutexLocker lock(&m_mutex);
    ScamAssessmentRecord best;
    if (!m_db || threadId.isEmpty())
        return best;
    const char *sql =
        "SELECT message_id, thread_id, account_id, risk_level, score, reasons_json, "
        "COALESCE(ai_verdict,''), COALESCE(ai_summary,''), COALESCE(ai_provider,''), "
        "COALESCE(user_verdict,''), checked_at "
        "FROM scam_assessments WHERE thread_id = ? ORDER BY checked_at DESC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return best;
    bindStr(stmt, 1, threadId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const ScamAssessmentRecord cur = readScamAssessmentRow(stmt);
        if (best.messageId.isEmpty()
            || riskSeverity(cur.effectiveRiskLevel()) > riskSeverity(best.effectiveRiskLevel())
            || (riskSeverity(cur.effectiveRiskLevel()) == riskSeverity(best.effectiveRiskLevel()) && cur.score > best.score)) {
            best = cur;
        }
    }
    sqlite3_finalize(stmt);
    return best;
}

QList<ScamAssessmentRecord> DbStore::flaggedScamAssessments(int limit) const {
    QMutexLocker lock(&m_mutex);
    QList<ScamAssessmentRecord> out;
    if (!m_db)
        return out;
    const char *sql =
        "SELECT message_id, thread_id, account_id, risk_level, score, reasons_json, "
        "COALESCE(ai_verdict,''), COALESCE(ai_summary,''), COALESCE(ai_provider,''), "
        "COALESCE(user_verdict,''), checked_at "
        "FROM scam_assessments "
        "WHERE COALESCE(user_verdict,'') != 'safe' "
        "AND (risk_level IN ('suspicious','likely_scam') OR ai_verdict IN ('suspicious','likely_scam') OR user_verdict = 'scam') "
        "ORDER BY checked_at DESC LIMIT ?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, std::max(1, limit));
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const ScamAssessmentRecord rec = readScamAssessmentRow(stmt);
        if (rec.isFlagged())
            out << rec;
    }
    sqlite3_finalize(stmt);
    return out;
}

QHash<QString, QString> DbStore::threadScamRiskMap() const {
    QMutexLocker lock(&m_mutex);
    QHash<QString, QString> map;
    if (!m_db)
        return map;
    const char *sql =
        "SELECT thread_id, risk_level, COALESCE(ai_verdict,''), COALESCE(user_verdict,'') "
        "FROM scam_assessments "
        "WHERE COALESCE(user_verdict,'') != 'safe' "
        "AND (risk_level IN ('suspicious','likely_scam') OR ai_verdict IN ('suspicious','likely_scam') OR user_verdict = 'scam');";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return map;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ScamAssessmentRecord tmp;
        tmp.threadId = textCol(stmt, 0);
        tmp.riskLevel = textCol(stmt, 1);
        tmp.aiVerdict = textCol(stmt, 2);
        tmp.userVerdict = textCol(stmt, 3);
        const QString eff = tmp.effectiveRiskLevel();
        if (riskSeverity(eff) > riskSeverity(map.value(tmp.threadId)))
            map.insert(tmp.threadId, eff);
    }
    sqlite3_finalize(stmt);
    return map;
}

bool DbStore::trustScamSender(const QString &email) {
    std::function<void()> cb;
    bool ok = false;
    {
        QMutexLocker lock(&m_mutex);
        const QString norm = email.trimmed().toLower();
        if (!m_db || norm.isEmpty())
            return false;
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "INSERT OR REPLACE INTO scam_trusted_senders(sender_email, created_at) VALUES (?, ?);",
                               -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        bindStr(stmt, 1, norm);
        sqlite3_bind_int64(stmt, 2, QDateTime::currentMSecsSinceEpoch());
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (ok)
            cb = m_syncMutationCb;
    }
    if (cb)
        cb();
    return ok;
}

bool DbStore::untrustScamSender(const QString &email) {
    QMutexLocker lock(&m_mutex);
    const QString norm = email.trimmed().toLower();
    if (!m_db || norm.isEmpty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM scam_trusted_senders WHERE sender_email = ?;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, norm);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QStringList DbStore::trustedScamSenders() const {
    QMutexLocker lock(&m_mutex);
    QStringList out;
    if (!m_db)
        return out;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT sender_email FROM scam_trusted_senders ORDER BY sender_email ASC;",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out << textCol(stmt, 0);
    sqlite3_finalize(stmt);
    return out;
}

bool DbStore::isScamSenderTrusted(const QString &email) const {
    QMutexLocker lock(&m_mutex);
    const QString norm = email.trimmed().toLower();
    if (!m_db || norm.isEmpty())
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT 1 FROM scam_trusted_senders WHERE sender_email = ? LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, norm);
    const bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

bool DbStore::hasSentReplyTo(const QString &email) const {
    QMutexLocker lock(&m_mutex);
    const QString norm = email.trimmed().toLower();
    if (!m_db || norm.isEmpty())
        return false;
    const char *sql = R"sql(
        SELECT 1 FROM messages m
        JOIN message_mailboxes mm ON mm.message_id = m.id
        JOIN mailboxes mb ON mb.id = mm.mailbox_id
        WHERE mb.role = 'sent' AND m.is_draft = 0
          AND LOWER(m.to_text) LIKE ?
        LIMIT 1;
    )sql";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bindStr(stmt, 1, QStringLiteral("%") + norm + QStringLiteral("%"));
    const bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

QStringList DbStore::knownEmailsForDisplayName(const QString &displayName) const {
    QMutexLocker lock(&m_mutex);
    QStringList out;
    const QString norm = displayName.trimmed().toLower();
    if (!m_db || norm.size() < 3)
        return out;
    QSet<QString> seen;

    // 1. Synced contacts (display_name or given + family name)
    const char *cSql =
        "SELECT primary_email, emails_json FROM contacts "
        "WHERE LOWER(TRIM(display_name)) = ? "
        "   OR LOWER(TRIM(COALESCE(given_name,'') || ' ' || COALESCE(family_name,''))) = ?;";
    sqlite3_stmt *cStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, cSql, -1, &cStmt, nullptr) == SQLITE_OK) {
        bindStr(cStmt, 1, norm);
        bindStr(cStmt, 2, norm);
        while (sqlite3_step(cStmt) == SQLITE_ROW) {
            const QString pe = textCol(cStmt, 0).trimmed().toLower();
            if (!pe.isEmpty() && !seen.contains(pe)) {
                seen.insert(pe);
                out << pe;
            }
            for (const auto &f : contactFieldsFromJson(textCol(cStmt, 1))) {
                const QString e = f.value.trimmed().toLower();
                if (!e.isEmpty() && !seen.contains(e)) {
                    seen.insert(e);
                    out << e;
                }
            }
        }
        sqlite3_finalize(cStmt);
    }

    // 2. Past messages from established correspondents (either replied to or sent >1 message historically)
    const char *mSql =
        "SELECT DISTINCT LOWER(TRIM(from_email)) FROM messages "
        "WHERE LOWER(TRIM(from_name)) = ? AND from_email != '' "
        "GROUP BY LOWER(TRIM(from_email)) "
        "HAVING COUNT(*) >= 1;";
    sqlite3_stmt *mStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, mSql, -1, &mStmt, nullptr) == SQLITE_OK) {
        bindStr(mStmt, 1, norm);
        while (sqlite3_step(mStmt) == SQLITE_ROW) {
            const QString e = textCol(mStmt, 0).trimmed().toLower();
            if (!e.isEmpty() && !seen.contains(e) && hasSentReplyTo(e)) {
                seen.insert(e);
                out << e;
            }
        }
        sqlite3_finalize(mStmt);
    }
    return out;
}

QList<CorrespondentRecord> DbStore::allKnownContactsAndCorrespondents() const {
    QMutexLocker lock(&m_mutex);
    QList<CorrespondentRecord> out;
    if (!m_db)
        return out;
    QSet<QString> seen;

    sqlite3_stmt *cStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT display_name, primary_email, emails_json FROM contacts;", -1, &cStmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(cStmt) == SQLITE_ROW) {
            const QString name = textCol(cStmt, 0).trimmed();
            const QString pe = textCol(cStmt, 1).trimmed().toLower();
            if (!pe.isEmpty() && !seen.contains(pe)) {
                seen.insert(pe);
                out << CorrespondentRecord{name, pe};
            }
            for (const auto &f : contactFieldsFromJson(textCol(cStmt, 2))) {
                const QString e = f.value.trimmed().toLower();
                if (!e.isEmpty() && !seen.contains(e)) {
                    seen.insert(e);
                    out << CorrespondentRecord{name, e};
                }
            }
        }
        sqlite3_finalize(cStmt);
    }

    // Include past recipients from Sent mail
    const char *sSql = R"sql(
        SELECT DISTINCT m.to_json FROM messages m
        JOIN message_mailboxes mm ON mm.message_id = m.id
        JOIN mailboxes mb ON mb.id = mm.mailbox_id
        WHERE mb.role = 'sent' AND m.is_draft = 0
        LIMIT 400;
    )sql";
    sqlite3_stmt *sStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sSql, -1, &sStmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(sStmt) == SQLITE_ROW) {
            for (const auto &a : emailListFromJson(textCol(sStmt, 0))) {
                const QString e = a.email.trimmed().toLower();
                if (!e.isEmpty() && !seen.contains(e)) {
                    seen.insert(e);
                    out << CorrespondentRecord{a.name.trimmed(), e};
                }
            }
        }
        sqlite3_finalize(sStmt);
    }
    return out;
}

QList<MessageRecord> DbStore::unassessedRecentInboundMessages(int limit) const {
    QMutexLocker lock(&m_mutex);
    QList<MessageRecord> out;
    if (!m_db)
        return out;
    const char *sql = R"sql(
        SELECT m.id FROM messages m
        LEFT JOIN scam_assessments sa ON sa.message_id = m.id
        WHERE sa.message_id IS NULL
          AND m.is_draft = 0
          AND EXISTS (
              SELECT 1 FROM message_mailboxes mm
              JOIN mailboxes mb ON mb.id = mm.mailbox_id
              WHERE mm.message_id = m.id AND mb.role = 'inbox'
          )
        ORDER BY m.date_ms DESC
        LIMIT ?;
    )sql";
    QStringList ids;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, std::max(1, limit));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        ids << textCol(stmt, 0);
    sqlite3_finalize(stmt);

    for (const QString &id : ids) {
        const MessageRecord m = message(id);
        if (!m.id.isEmpty())
            out << m;
    }
    return out;
}

const QSet<QString> &DbStore::syncablePreferenceKeys() {
    static const QSet<QString> kAllowed = {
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
    return kAllowed;
}

void DbStore::setSyncableMutationCallback(std::function<void()> cb) {
    QMutexLocker lock(&m_mutex);
    m_syncMutationCb = std::move(cb);
}

QJsonObject DbStore::exportSyncableState(qint64 sinceMs) const {
    QMutexLocker lock(&m_mutex);
    QJsonObject out;
    out.insert(QStringLiteral("schema_version"), 1);
    out.insert(QStringLiteral("exported_at"), QDateTime::currentMSecsSinceEpoch());

    QJsonArray trustedArr;
    QJsonArray remoteImgArr;
    QJsonArray verdictsArr;
    QJsonObject prefsObj;

    if (!m_db) {
        out.insert(QStringLiteral("scam_trusted_senders"), trustedArr);
        out.insert(QStringLiteral("remote_image_allowlist"), remoteImgArr);
        out.insert(QStringLiteral("scam_user_verdicts"), verdictsArr);
        out.insert(QStringLiteral("preferences"), prefsObj);
        return out;
    }

    // 1. Trusted Scam Shield senders
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db,
                               "SELECT sender_email, created_at FROM scam_trusted_senders "
                               "WHERE created_at >= ? ORDER BY sender_email ASC;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, sinceMs);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const QString email = textCol(stmt, 0).trimmed().toLower();
                if (email.isEmpty())
                    continue;
                QJsonObject row;
                row.insert(QStringLiteral("sender_email"), email);
                row.insert(QStringLiteral("created_at"), sqlite3_column_int64(stmt, 1));
                trustedArr.append(row);
            }
            sqlite3_finalize(stmt);
        }
    }

    // 2. Remote image allowlist ("sender" and "thread" entries)
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db,
                               "SELECT kind, value, created_at FROM remote_image_allowlist "
                               "WHERE kind IN ('sender', 'thread') AND created_at >= ? "
                               "ORDER BY kind ASC, value ASC;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, sinceMs);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const QString kind = textCol(stmt, 0).trimmed();
                const QString value = (kind == QLatin1String("sender"))
                                          ? textCol(stmt, 1).trimmed().toLower()
                                          : textCol(stmt, 1).trimmed();
                if (kind.isEmpty() || value.isEmpty())
                    continue;
                QJsonObject row;
                row.insert(QStringLiteral("kind"), kind);
                row.insert(QStringLiteral("value"), value);
                row.insert(QStringLiteral("created_at"), sqlite3_column_int64(stmt, 2));
                remoteImgArr.append(row);
            }
            sqlite3_finalize(stmt);
        }
    }

    // 3. Explicit user Scam Shield verdicts ("safe" or "scam")
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db,
                               "SELECT message_id, thread_id, account_id, user_verdict, checked_at "
                               "FROM scam_assessments "
                               "WHERE COALESCE(user_verdict, '') != '' AND checked_at >= ? "
                               "ORDER BY checked_at ASC, message_id ASC;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, sinceMs);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const QString msgId = textCol(stmt, 0).trimmed();
                const QString verdict = textCol(stmt, 3).trimmed().toLower();
                if (msgId.isEmpty() || (verdict != QLatin1String("safe") && verdict != QLatin1String("scam")))
                    continue;
                QJsonObject row;
                row.insert(QStringLiteral("message_id"), msgId);
                row.insert(QStringLiteral("thread_id"), textCol(stmt, 1).trimmed());
                row.insert(QStringLiteral("account_id"), textCol(stmt, 2).trimmed());
                row.insert(QStringLiteral("user_verdict"), verdict);
                row.insert(QStringLiteral("checked_at"), sqlite3_column_int64(stmt, 4));
                verdictsArr.append(row);
            }
            sqlite3_finalize(stmt);
        }
    }

    // 4. Non-secret whitelisted preferences ONLY (never API keys, tokens, or passwords)
    {
        const QSet<QString> &allowed = syncablePreferenceKeys();
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT key, value FROM settings ORDER BY key ASC;",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const QString key = textCol(stmt, 0);
                if (allowed.contains(key))
                    prefsObj.insert(key, textCol(stmt, 1));
            }
            sqlite3_finalize(stmt);
        }
    }

    out.insert(QStringLiteral("scam_trusted_senders"), trustedArr);
    out.insert(QStringLiteral("remote_image_allowlist"), remoteImgArr);
    out.insert(QStringLiteral("scam_user_verdicts"), verdictsArr);
    out.insert(QStringLiteral("preferences"), prefsObj);
    return out;
}

bool DbStore::mergeSyncableState(const QJsonObject &snapshot) {
    QMutexLocker lock(&m_mutex);
    if (!m_db)
        return false;
    if (snapshot.contains(QStringLiteral("schema_version"))
        && snapshot.value(QStringLiteral("schema_version")).toInt(-1) != 1) {
        return false;
    }

    if (!exec(QStringLiteral("BEGIN IMMEDIATE;")))
        return false;

    auto rollbackAndFail = [&]() {
        exec(QStringLiteral("ROLLBACK;"));
        return false;
    };

    // 1. Merge scam_trusted_senders (keep newer created_at)
    const QJsonArray trustedArr = snapshot.value(QStringLiteral("scam_trusted_senders")).toArray();
    if (!trustedArr.isEmpty()) {
        const char *sql =
            "INSERT INTO scam_trusted_senders(sender_email, created_at) VALUES (?, ?) "
            "ON CONFLICT(sender_email) DO UPDATE SET "
            "    created_at = MAX(scam_trusted_senders.created_at, excluded.created_at);";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return rollbackAndFail();
        for (const auto &v : trustedArr) {
            if (!v.isObject())
                continue;
            const QJsonObject obj = v.toObject();
            const QString email = obj.value(QStringLiteral("sender_email")).toString().trimmed().toLower();
            if (email.isEmpty())
                continue;
            const qint64 createdAt = std::max<qint64>(0, obj.value(QStringLiteral("created_at")).toInteger(0));
            sqlite3_reset(stmt);
            bindStr(stmt, 1, email);
            sqlite3_bind_int64(stmt, 2, createdAt);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                sqlite3_finalize(stmt);
                return rollbackAndFail();
            }
        }
        sqlite3_finalize(stmt);
    }

    // 2. Merge remote_image_allowlist (keep newer created_at, allow "sender" and "thread")
    const QJsonArray remoteImgArr = snapshot.value(QStringLiteral("remote_image_allowlist")).toArray();
    if (!remoteImgArr.isEmpty()) {
        const char *sql =
            "INSERT INTO remote_image_allowlist(kind, value, created_at) VALUES (?, ?, ?) "
            "ON CONFLICT(kind, value) DO UPDATE SET "
            "    created_at = MAX(remote_image_allowlist.created_at, excluded.created_at);";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return rollbackAndFail();
        for (const auto &v : remoteImgArr) {
            if (!v.isObject())
                continue;
            const QJsonObject obj = v.toObject();
            const QString kind = obj.value(QStringLiteral("kind")).toString().trimmed();
            if (kind != QLatin1String("sender") && kind != QLatin1String("thread"))
                continue;
            const QString val = (kind == QLatin1String("sender"))
                                    ? obj.value(QStringLiteral("value")).toString().trimmed().toLower()
                                    : obj.value(QStringLiteral("value")).toString().trimmed();
            if (val.isEmpty())
                continue;
            const qint64 createdAt = std::max<qint64>(0, obj.value(QStringLiteral("created_at")).toInteger(0));
            sqlite3_reset(stmt);
            bindStr(stmt, 1, kind);
            bindStr(stmt, 2, val);
            sqlite3_bind_int64(stmt, 3, createdAt);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                sqlite3_finalize(stmt);
                return rollbackAndFail();
            }
        }
        sqlite3_finalize(stmt);
    }

    // 3. Merge scam_user_verdicts (FK-safe: only when message_id exists locally; LWW by checked_at)
    const QJsonArray verdictsArr = snapshot.value(QStringLiteral("scam_user_verdicts")).toArray();
    if (!verdictsArr.isEmpty()) {
        sqlite3_stmt *msgCheckStmt = nullptr;
        sqlite3_stmt *existingStmt = nullptr;
        sqlite3_stmt *insStmt = nullptr;
        sqlite3_stmt *updStmt = nullptr;

        auto cleanup = [&]() {
            if (msgCheckStmt) sqlite3_finalize(msgCheckStmt);
            if (existingStmt) sqlite3_finalize(existingStmt);
            if (insStmt) sqlite3_finalize(insStmt);
            if (updStmt) sqlite3_finalize(updStmt);
        };

        const char *msgSql = "SELECT thread_id, account_id FROM messages WHERE id = ? LIMIT 1;";
        const char *selSql = "SELECT checked_at FROM scam_assessments WHERE message_id = ? LIMIT 1;";
        const char *insSql =
            "INSERT INTO scam_assessments(message_id, thread_id, account_id, risk_level, score, "
            "                             reasons_json, ai_verdict, ai_summary, ai_provider, user_verdict, checked_at) "
            "VALUES (?, ?, ?, ?, ?, '[]', '', '', '', ?, ?);";
        const char *updSql =
            "UPDATE scam_assessments "
            "SET user_verdict = ?, "
            "    risk_level = CASE WHEN ? = 'scam' THEN 'likely_scam' ELSE risk_level END, "
            "    score = CASE WHEN ? = 'scam' THEN MAX(score, 90) ELSE score END, "
            "    checked_at = ? "
            "WHERE message_id = ?;";

        if (sqlite3_prepare_v2(m_db, msgSql, -1, &msgCheckStmt, nullptr) != SQLITE_OK
            || sqlite3_prepare_v2(m_db, selSql, -1, &existingStmt, nullptr) != SQLITE_OK
            || sqlite3_prepare_v2(m_db, insSql, -1, &insStmt, nullptr) != SQLITE_OK
            || sqlite3_prepare_v2(m_db, updSql, -1, &updStmt, nullptr) != SQLITE_OK) {
            cleanup();
            return rollbackAndFail();
        }

        for (const auto &v : verdictsArr) {
            if (!v.isObject())
                continue;
            const QJsonObject obj = v.toObject();
            const QString msgId = obj.value(QStringLiteral("message_id")).toString().trimmed();
            const QString verdict = obj.value(QStringLiteral("user_verdict")).toString().trimmed().toLower();
            if (msgId.isEmpty() || (verdict != QLatin1String("safe") && verdict != QLatin1String("scam")))
                continue;
            const qint64 incomingCheckedAt = std::max<qint64>(0, obj.value(QStringLiteral("checked_at")).toInteger(0));

            // Ensure referenced message exists in local messages table so FK constraints never fail
            sqlite3_reset(msgCheckStmt);
            bindStr(msgCheckStmt, 1, msgId);
            if (sqlite3_step(msgCheckStmt) != SQLITE_ROW)
                continue;
            const QString localThreadId = textCol(msgCheckStmt, 0);
            const QString localAccountId = textCol(msgCheckStmt, 1);

            sqlite3_reset(existingStmt);
            bindStr(existingStmt, 1, msgId);
            const bool hasLocal = (sqlite3_step(existingStmt) == SQLITE_ROW);
            if (!hasLocal) {
                const QString tid = obj.value(QStringLiteral("thread_id")).toString().trimmed();
                const QString aid = obj.value(QStringLiteral("account_id")).toString().trimmed();
                const bool isScam = (verdict == QLatin1String("scam"));
                sqlite3_reset(insStmt);
                bindStr(insStmt, 1, msgId);
                bindStr(insStmt, 2, tid.isEmpty() ? localThreadId : tid);
                bindStr(insStmt, 3, aid.isEmpty() ? localAccountId : aid);
                bindStr(insStmt, 4, isScam ? QStringLiteral("likely_scam") : QStringLiteral("safe"));
                sqlite3_bind_int(insStmt, 5, isScam ? 90 : 0);
                bindStr(insStmt, 6, verdict);
                sqlite3_bind_int64(insStmt, 7, incomingCheckedAt);
                if (sqlite3_step(insStmt) != SQLITE_DONE) {
                    cleanup();
                    return rollbackAndFail();
                }
            } else {
                const qint64 localCheckedAt = sqlite3_column_int64(existingStmt, 0);
                if (incomingCheckedAt > localCheckedAt) {
                    sqlite3_reset(updStmt);
                    bindStr(updStmt, 1, verdict);
                    bindStr(updStmt, 2, verdict);
                    bindStr(updStmt, 3, verdict);
                    sqlite3_bind_int64(updStmt, 4, incomingCheckedAt);
                    bindStr(updStmt, 5, msgId);
                    if (sqlite3_step(updStmt) != SQLITE_DONE) {
                        cleanup();
                        return rollbackAndFail();
                    }
                }
            }
        }
        cleanup();
    }

    // 4. Merge strictly whitelisted preferences ONLY (reject/ignore any secret or unknown keys)
    const QJsonObject prefsObj = snapshot.value(QStringLiteral("preferences")).toObject();
    if (!prefsObj.isEmpty()) {
        const QSet<QString> &allowed = syncablePreferenceKeys();
        const char *sql =
            "INSERT INTO settings(key, value) VALUES (?, ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value;";
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return rollbackAndFail();
        for (auto it = prefsObj.constBegin(); it != prefsObj.constEnd(); ++it) {
            if (!allowed.contains(it.key()))
                continue;
            QString val;
            if (it.value().isString())
                val = it.value().toString();
            else if (it.value().isBool())
                val = it.value().toBool() ? QStringLiteral("1") : QStringLiteral("0");
            else if (it.value().isDouble())
                val = QString::number(it.value().toInteger());
            else
                continue;

            sqlite3_reset(stmt);
            bindStr(stmt, 1, it.key());
            bindStr(stmt, 2, val);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                sqlite3_finalize(stmt);
                return rollbackAndFail();
            }
        }
        sqlite3_finalize(stmt);
    }

    return exec(QStringLiteral("COMMIT;"));
}
