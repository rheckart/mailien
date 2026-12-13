#pragma once

#include "db_store.h"
#include "phase2_manager.h"
#include "scam_shield.h"
#include "sync_engine.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <functional>

struct McpPolicy {
    bool enabled = true;
    bool allowSend = true;
    bool allowPermanentDelete = true;
};

class McpServer : public QObject {
    Q_OBJECT
public:
    McpServer(DbStore *db, SyncEngine *syncEngine, Phase2Manager *phase2,
              bool demoMode = false, QObject *parent = nullptr, ScamShield *scamShield = nullptr);
    ~McpServer() override = default;

    void setPolicy(const McpPolicy &policy) { m_policy = policy; }
    McpPolicy policy() const { return m_policy; }

    // Handles a raw JSON-RPC 2.0 payload (single object or batch array).
    // Calls respond({}) when no response should be sent (notifications only).
    void handlePayload(const QByteArray &rawJson,
                       std::function<void(const QByteArray &responseJson)> respond);

    QJsonArray listToolsJson() const;
    QJsonArray listResourcesJson() const;
    QJsonArray listResourceTemplatesJson() const;
    QJsonArray listPromptsJson() const;

signals:
    void toolExecuted(const QString &toolName, bool ok);

private:
    void handleSingleRequest(const QJsonObject &req,
                             std::function<void(const QJsonObject &response, bool hasResponse)> cb);
    void dispatchTool(const QString &name, const QJsonObject &args,
                      std::function<void(const QJsonObject &result, bool isError)> cb);
    void dispatchResourceRead(const QString &uri,
                              std::function<void(const QJsonObject &result, int errCode, const QString &errMsg)> cb);
    QJsonObject dispatchPromptGet(const QString &name, const QJsonObject &args,
                                  int *errCode, QString *errMsg) const;

    // Identity & formatting helpers
    bool resolveIdentity(const QString &accountId, const QString &identityId,
                         const QString &fromEmail, IdentityRecord *out, QString *errOut) const;
    QString resolveMailboxRemoteId(const QString &accountId, const QString &labelSpec) const;
    QString formatSignatureHtml(const IdentityRecord &id) const;

    // Mail tool handlers
    void toolListAccounts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolListMailboxes(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolListThreads(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSearchEmails(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolGetThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolGetMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolDownloadAttachment(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolUpdateThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolDeleteThread(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSyncMail(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSendEmail(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolReplyToMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolForwardMessage(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolListDrafts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSaveDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolDeleteDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSendDraft(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);

    // Calendar & Invite tool handlers
    void toolListCalendars(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolListCalendarEvents(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSaveCalendarEvent(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolDeleteCalendarEvent(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolRsvpInvite(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);

    // Contacts tool handlers
    void toolListAddressBooks(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSearchContacts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolSaveContact(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolDeleteContact(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);

    // Scam Shield tool handlers
    void toolCheckEmailScam(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);
    void toolListScamAlerts(const QJsonObject &args, std::function<void(const QJsonObject &, bool)> cb);

    DbStore *m_db = nullptr;
    SyncEngine *m_syncEngine = nullptr;
    Phase2Manager *m_phase2 = nullptr;
    ScamShield *m_scamShield = nullptr;
    bool m_demoMode = false;
    McpPolicy m_policy;
};
