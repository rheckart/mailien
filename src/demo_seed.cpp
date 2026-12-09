#include "demo_seed.h"
#include "db_store.h"

#include <QDateTime>

void DemoSeed::seed(DbStore *db) {
    if (!db || !db->isOpen())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 hour = 3600LL * 1000LL;

    AccountRecord fm;
    fm.id = "demo_fastmail";
    fm.provider = "fastmail_jmap";
    fm.displayName = "Maya Lin";
    fm.email = "maya.lin@fastmail.example";
    fm.serverUrl = "https://api.fastmail.com/jmap/session";
    fm.caldavUrl = "https://caldav.fastmail.com";
    fm.carddavUrl = "https://carddav.fastmail.com";
    fm.hasAppPassword = true;
    fm.status = "ok";
    fm.lastSyncAt = now - 60000;
    fm.sortOrder = 0;
    db->upsertAccount(fm);

    IdentityRecord fmId1{"demo_fm_id1", fm.id, "id1", "Maya Lin", "maya.lin@fastmail.example", {}, "<p>Best,<br>Maya</p>", true};
    IdentityRecord fmId2{"demo_fm_id2", fm.id, "id2", "Maya (Product)", "team@fastmail.example", {}, "<p>Maya Lin — Product</p>", false};
    db->replaceIdentities(fm.id, {fmId1, fmId2});

    QList<MailboxRecord> fmBoxes{
        {"demo_fm_inbox", fm.id, "fm_inbox", "Inbox", "Inbox", {}, "inbox", {}, 0, 4, 2},
        {"demo_fm_archive", fm.id, "fm_archive", "Archive", "Archive", {}, "archive", {}, 1, 2, 0},
        {"demo_fm_sent", fm.id, "fm_sent", "Sent", "Sent", {}, "sent", {}, 2, 2, 0},
        {"demo_fm_drafts", fm.id, "fm_drafts", "Drafts", "Drafts", {}, "drafts", {}, 3, 0, 0},
        {"demo_fm_trash", fm.id, "fm_trash", "Trash", "Trash", {}, "trash", {}, 4, 1, 0},
        {"demo_fm_work", fm.id, "fm_work", "Work", "Work", {}, {}, "#6C9EFF", 10, 3, 1},
        {"demo_fm_releases", fm.id, "fm_releases", "Releases", "Work / Releases", "fm_work", {}, "#8BCBB1", 11, 2, 1},
        {"demo_fm_receipts", fm.id, "fm_receipts", "Receipts", "Receipts", {}, {}, "#E5C07B", 12, 1, 0},
        {"demo_fm_travel", fm.id, "fm_travel", "Travel", "Travel", {}, {}, "#C39BFF", 13, 1, 0},
    };
    db->upsertMailboxes(fm.id, fmBoxes, true);

    AccountRecord gm;
    gm.id = "demo_gmail";
    gm.provider = "gmail_oauth";
    gm.displayName = "Maya Projects";
    gm.email = "maya.projects@gmail.example";
    gm.status = "ok";
    gm.lastSyncAt = now - 120000;
    gm.sortOrder = 1;
    db->upsertAccount(gm);

    IdentityRecord gmId1{"demo_gm_id1", gm.id, "maya.projects@gmail.example", "Maya Projects", "maya.projects@gmail.example", {}, {}, true};
    db->replaceIdentities(gm.id, {gmId1});

    QList<MailboxRecord> gmBoxes{
        {"demo_gm_inbox", gm.id, "INBOX", "Inbox", "Inbox", {}, "inbox", {}, 0, 2, 1},
        {"demo_gm_starred", gm.id, "STARRED", "Starred", "Starred", {}, "starred", {}, 1, 1, 0},
        {"demo_gm_sent", gm.id, "SENT", "Sent", "Sent", {}, "sent", {}, 2, 1, 0},
        {"demo_gm_drafts", gm.id, "DRAFT", "Drafts", "Drafts", {}, "drafts", {}, 3, 0, 0},
        {"demo_gm_trash", gm.id, "TRASH", "Trash", "Trash", {}, "trash", {}, 4, 0, 0},
        {"demo_gm_eng", fm.id.isEmpty() ? "" : gm.id, "lbl_eng", "Engineering", "Engineering", {}, {}, "#7AA2F7", 10, 2, 1},
        {"demo_gm_inv", gm.id, "lbl_inv", "Invoices", "Invoices", {}, {}, "#FF9E64", 11, 1, 0},
    };
    gmBoxes[5].accountId = gm.id;
    gmBoxes[5].id = "demo_gm_eng";
    db->upsertMailboxes(gm.id, gmBoxes, true);

    QList<MessageRecord> fmMsgs;
    {
        MessageRecord m1;
        m1.accountId = fm.id;
        m1.remoteId = "fm_m1";
        m1.remoteThreadId = "fm_t1";
        m1.fromName = "Soren Lindqvist";
        m1.fromEmail = "soren@nordicstudio.example";
        m1.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m1.subject = "Release checklist for v0.4 on Omarchy";
        m1.bodyText = "Hi Maya,\n\nI verified the Wayland compositor rules and Hyprland corner rounding. Ready to tag once labels sync checks out.\n\nBest,\nSoren";
        m1.bodyHtml = "<p>Hi Maya,</p><p>I verified the Wayland compositor rules and Hyprland corner rounding. Ready to tag once <strong>labels sync</strong> checks out.</p><p>Best,<br>Soren</p>";
        m1.snippet = "I verified the Wayland compositor rules and Hyprland corner rounding. Ready to tag once labels sync checks out.";
        m1.dateMs = now - 3 * hour;
        m1.isRead = true;
        m1.isStarred = true;
        m1.remoteMailboxIds = {"fm_inbox", "fm_work", "fm_releases"};
        fmMsgs << m1;

        MessageRecord m2;
        m2.accountId = fm.id;
        m2.remoteId = "fm_m2";
        m2.remoteThreadId = "fm_t1";
        m2.fromName = "Maya Lin";
        m2.fromEmail = "maya.lin@fastmail.example";
        m2.to = {{"Soren Lindqvist", "soren@nordicstudio.example"}};
        m2.subject = "Release checklist for v0.4 on Omarchy";
        m2.bodyText = "Looks crisp. Can you attach the updated test matrix before tonight?";
        m2.bodyHtml = "<p>Looks crisp. Can you attach the updated test matrix before tonight?</p>";
        m2.snippet = "Looks crisp. Can you attach the updated test matrix before tonight?";
        m2.dateMs = now - 2 * hour;
        m2.isRead = true;
        m2.isStarred = false;
        m2.remoteMailboxIds = {"fm_sent", "fm_work", "fm_releases"};
        fmMsgs << m2;

        MessageRecord m3;
        m3.accountId = fm.id;
        m3.remoteId = "fm_m3";
        m3.remoteThreadId = "fm_t1";
        m3.fromName = "Soren Lindqvist";
        m3.fromEmail = "soren@nordicstudio.example";
        m3.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m3.subject = "Release checklist for v0.4 on Omarchy";
        m3.bodyText = "Attached! JMAP archive and delete mutations were verified against the server with zero silent failures.";
        m3.bodyHtml = "<p>Attached! JMAP archive and delete mutations were verified against the server with zero silent failures.</p><blockquote>All 24 label and archive assertions passed.</blockquote>";
        m3.snippet = "Attached! JMAP archive and delete mutations were verified against the server with zero silent failures.";
        m3.dateMs = now - 15 * 60000;
        m3.isRead = false;
        m3.isStarred = true;
        m3.hasAttachments = true;
        m3.remoteMailboxIds = {"fm_inbox", "fm_work", "fm_releases"};
        AttachmentRecord att;
        att.id = fm.id + "::m::fm_m3::a::0";
        att.filename = "release-matrix-v0.4.pdf";
        att.mimeType = "application/pdf";
        att.sizeBytes = 148290;
        m3.attachments << att;
        fmMsgs << m3;
    }

    {
        MessageRecord m4;
        m4.accountId = fm.id;
        m4.remoteId = "fm_m4";
        m4.remoteThreadId = "fm_t2";
        m4.fromName = "Clara Vance";
        m4.fromEmail = "clara@designworks.example";
        m4.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m4.subject = "Weekend flight itinerary to Copenhagen";
        m4.bodyText = "Booking reference K9X4LM is confirmed for Friday morning.";
        m4.bodyHtml = "<p>Booking reference <strong>K9X4LM</strong> is confirmed for Friday morning.</p><p><img src=\"https://cdn.designworks.example/banner.png\" alt=\"Flight banner\"></p>";
        m4.snippet = "Booking reference K9X4LM is confirmed for Friday morning.";
        m4.dateMs = now - 5 * hour;
        m4.isRead = false;
        m4.hasRemoteImages = true;
        m4.remoteMailboxIds = {"fm_inbox", "fm_travel"};
        fmMsgs << m4;
    }

    {
        MessageRecord m5;
        m5.accountId = fm.id;
        m5.remoteId = "fm_m5";
        m5.remoteThreadId = "fm_t3";
        m5.fromName = "Fastmail Billing";
        m5.fromEmail = "billing@fastmail.example";
        m5.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m5.subject = "Annual workspace renewal receipt";
        m5.bodyText = "Thank you for renewing your Fastmail Duo plan. Your archived receipt is kept under Receipts.";
        m5.bodyHtml = "<p>Thank you for renewing your Fastmail Duo plan. Your archived receipt is kept under <code>Receipts</code>.</p>";
        m5.snippet = "Thank you for renewing your Fastmail Duo plan. Your archived receipt is kept under Receipts.";
        m5.dateMs = now - 26 * hour;
        m5.isRead = true;
        m5.remoteMailboxIds = {"fm_receipts"}; // Archived in Labels mode!
        fmMsgs << m5;
    }

    {
        MessageRecord m6;
        m6.accountId = fm.id;
        m6.remoteId = "fm_m6";
        m6.remoteThreadId = "fm_t4";
        m6.fromName = "Promo Bot";
        m6.fromEmail = "noreply@deals.example";
        m6.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m6.subject = "Expired conference early-bird notice";
        m6.bodyText = "Moved to trash.";
        m6.snippet = "Moved to trash.";
        m6.dateMs = now - 48 * hour;
        m6.isRead = true;
        m6.remoteMailboxIds = {"fm_trash"};
        fmMsgs << m6;
    }

    db->upsertMessagesBatch(fm.id, fmMsgs, true);

    QList<MessageRecord> gmMsgs;
    {
        MessageRecord g1;
        g1.accountId = gm.id;
        g1.remoteId = "gm_m1";
        g1.remoteThreadId = "gm_t1";
        g1.fromName = "Devon Park";
        g1.fromEmail = "devon@osscloud.example";
        g1.to = {{"Maya Projects", "maya.projects@gmail.example"}};
        g1.subject = "Gmail OAuth Desktop client scopes review";
        g1.bodyText = "Everything looks clean with your own Google Cloud Desktop OAuth project. Testing mode tokens expire weekly, and Mailien prompts cleanly to reconnect.";
        g1.bodyHtml = "<p>Everything looks clean with your own Google Cloud Desktop OAuth project.</p><p>Testing mode tokens expire weekly, and Mailien prompts cleanly to reconnect.</p>";
        g1.snippet = "Everything looks clean with your own Google Cloud Desktop OAuth project.";
        g1.dateMs = now - 40 * 60000;
        g1.isRead = false;
        g1.isStarred = true;
        g1.remoteMailboxIds = {"INBOX", "STARRED", "lbl_eng"};
        gmMsgs << g1;

        MessageRecord g2;
        g2.accountId = gm.id;
        g2.remoteId = "gm_m2";
        g2.remoteThreadId = "gm_t2";
        g2.fromName = "Cloud Compute Invoice";
        g2.fromEmail = "invoices@compute.example";
        g2.to = {{"Maya Projects", "maya.projects@gmail.example"}};
        g2.subject = "November build runners invoice #INV-8841";
        g2.bodyText = "Total due: $18.40 (Auto-paid).";
        g2.snippet = "Total due: $18.40 (Auto-paid).";
        g2.dateMs = now - 30 * hour;
        g2.isRead = true;
        g2.remoteMailboxIds = {"INBOX", "lbl_inv"};
        gmMsgs << g2;
    }
    db->upsertMessagesBatch(gm.id, gmMsgs, true);
}
