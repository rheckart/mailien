#include "demo_seed.h"
#include "db_store.h"
#include "ical_codec.h"
#include "vcard_codec.h"

#include <QDateTime>
#include <QTimeZone>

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
        {"demo_fm_drafts", fm.id, "fm_drafts", "Drafts", "Drafts", {}, "drafts", {}, 3, 1, 0},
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

    {
        MessageRecord m7;
        m7.accountId = fm.id;
        m7.remoteId = "fm_m7";
        m7.remoteThreadId = "fm_t5";
        m7.fromName = "Clara Vance";
        m7.fromEmail = "clara@designworks.example";
        m7.to = {{"Maya Lin", "maya.lin@fastmail.example"}};
        m7.cc = {{"Devon Park", "devon@osscloud.example"}};
        m7.subject = "Invitation: Q1 Product Roadmap Review";
        m7.bodyText = "Hi Maya,\n\nPlease RSVP for tomorrow's Q1 Product Roadmap Review at 11:00 in Boardroom North.\n\nAgenda:\n- Offline CalDAV cache\n- System tray reminder cadence\n\nBest,\nClara";
        m7.bodyHtml = "<p>Hi Maya,</p><p>Please RSVP for tomorrow's <strong>Q1 Product Roadmap Review</strong> at 11:00 in Boardroom North.</p><ul><li>Offline CalDAV cache</li><li>System tray reminder cadence</li></ul><p>Best,<br>Clara</p>";
        m7.snippet = "Please RSVP for tomorrow's Q1 Product Roadmap Review at 11:00 in Boardroom North.";
        m7.dateMs = now - 8 * hour;
        m7.isRead = false;
        m7.hasAttachments = true;
        m7.remoteMailboxIds = {"fm_inbox", "fm_work"};
        AttachmentRecord icsAtt;
        icsAtt.id = fm.id + "::m::fm_m7::a::0";
        icsAtt.filename = "invite.ics";
        icsAtt.mimeType = "text/calendar; method=REQUEST";
        icsAtt.sizeBytes = 1024;
        icsAtt.contentId = "demo-rsvp-roadmap-review@mailien.example";
        m7.attachments << icsAtt;
        fmMsgs << m7;
    }

    {
        MessageRecord m8;
        m8.accountId = fm.id;
        m8.remoteId = "fm_m8";
        m8.remoteThreadId = "fm_t6";
        m8.fromName = "Maya Lin";
        m8.fromEmail = "maya.lin@fastmail.example";
        m8.to = {{"Soren Lindqvist", "soren@nordicstudio.example"}};
        m8.cc = {{"Clara Vance", "clara@designworks.example"}};
        m8.subject = "Draft: v0.5 release notes outline";
        m8.bodyText = "Hi Soren,\n\nHere is a rough outline for the v0.5 notes on Omarchy <https://omarchy.org/>:\n- Editable drafts\n- Faster JMAP sync\n\nLet me know what else we should include.";
        m8.bodyHtml = "<p>Hi Soren,</p><p>Here is a rough outline for the <strong>v0.5 notes</strong> on <a href=\"https://omarchy.org/\">Omarchy</a>:</p><ul><li>Editable drafts</li><li>Faster JMAP sync</li></ul><p>Let me know what else we should include.</p>";
        m8.snippet = "Here is a rough outline for the v0.5 notes: Editable drafts, Faster JMAP sync.";
        m8.dateMs = now - 45 * 60000;
        m8.isRead = true;
        m8.isDraft = true;
        m8.remoteMailboxIds = {"fm_drafts"};
        fmMsgs << m8;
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

    // Calendars
    CalendarRecord fmPersonal{"demo_fm::cal::personal", fm.id, "personal", "Personal", "#529972", "ctag_pers_1", true, false, true};
    CalendarRecord fmWork{"demo_fm::cal::work", fm.id, "work", "Work", "#3B82F6", "ctag_work_1", true, false, false};
    db->upsertCalendars(fm.id, {fmPersonal, fmWork}, true);

    CalendarRecord gmPrimary{"demo_gm::cal::primary", gm.id, "primary", "Maya's Calendar", "#E0A82E", "ctag_gm_1", true, false, true};
    CalendarRecord gmHolidays{"demo_gm::cal::holidays", gm.id, "holidays", "US Holidays", "#8B5CF6", "ctag_hol_1", true, true, false};
    db->upsertCalendars(gm.id, {gmPrimary, gmHolidays}, true);

    // Calendar Events around current local date/time
    const QDateTime nowDt = QDateTime::currentDateTime();
    const QDate today = nowDt.date();
    const QString localTzId = QString::fromUtf8(QTimeZone::systemTimeZoneId());

    auto makeLocalMs = [](const QDate &d, int h, int min) -> qint64 {
        return QDateTime(d, QTime(h, min, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
    };
    auto makeAllDayMs = [](const QDate &d) -> qint64 {
        return QDateTime(d, QTime(0, 0, 0), QTimeZone::LocalTime).toMSecsSinceEpoch();
    };
    auto finalizeEvent = [&](CalendarEventRecord ev) -> CalendarEventRecord {
        if (!ev.allDay && ev.timezone.isEmpty())
            ev.timezone = localTzId;
        ev.rawIcs = QString::fromUtf8(IcalCodec::serializeEvent(ev));
        return ev;
    };

    QList<CalendarEventRecord> fmPersonalEvents;
    {
        CalendarEventRecord lunch;
        lunch.id = "demo_fm::cal::personal::ev::team_lunch";
        lunch.accountId = fm.id;
        lunch.calendarId = fmPersonal.id;
        lunch.remoteId = "team_lunch.ics";
        lunch.uid = "demo-ev-team-lunch@mailien.example";
        lunch.title = "Team Lunch at Torvehallerne";
        lunch.location = "Torvehallerne KBH";
        lunch.description = "Casual lunch with Soren and Clara to celebrate the v0.4 milestone.";
        const QDate lunchDate = today.addDays(today.dayOfWeek() <= 4 ? 2 : -2);
        lunch.startMs = makeLocalMs(lunchDate, 12, 0);
        lunch.endMs = makeLocalMs(lunchDate, 13, 15);
        lunch.attendees = {
            {"Maya Lin", "maya.lin@fastmail.example", "ACCEPTED", "REQ-PARTICIPANT"},
            {"Soren Lindqvist", "soren@nordicstudio.example", "ACCEPTED", "REQ-PARTICIPANT"},
            {"Clara Vance", "clara@designworks.example", "ACCEPTED", "REQ-PARTICIPANT"},
        };
        lunch.rsvpStatus = "ACCEPTED";
        lunch.reminderMinutes = 15;
        fmPersonalEvents << finalizeEvent(lunch);

        CalendarEventRecord run;
        run.id = "demo_fm::cal::personal::ev::morning_run";
        run.accountId = fm.id;
        run.calendarId = fmPersonal.id;
        run.remoteId = "morning_run.ics";
        run.uid = "demo-ev-morning-run@mailien.example";
        run.title = "Morning Run — Fælledparken";
        run.location = "Fælledparken";
        run.description = "5 km easy loop before morning standup.";
        run.startMs = makeLocalMs(today.addDays(-3), 7, 30);
        run.endMs = makeLocalMs(today.addDays(-3), 8, 15);
        run.rrule = "FREQ=DAILY;INTERVAL=2;COUNT=10";
        run.reminderMinutes = 15;
        fmPersonalEvents << finalizeEvent(run);

        CalendarEventRecord flight;
        flight.id = "demo_fm::cal::personal::ev::flight_cph";
        flight.accountId = fm.id;
        flight.calendarId = fmPersonal.id;
        flight.remoteId = "flight_cph.ics";
        flight.uid = "demo-ev-flight-cph@mailien.example";
        flight.title = "Flight SK1420 to Copenhagen";
        flight.location = "Terminal 2 — Gate B14";
        flight.description = "Booking reference K9X4LM confirmed.";
        flight.startMs = makeLocalMs(today.addDays(3), 8, 30);
        flight.endMs = makeLocalMs(today.addDays(3), 10, 15);
        flight.reminderMinutes = 60;
        fmPersonalEvents << finalizeEvent(flight);
    }
    db->upsertCalendarEvents(fm.id, fmPersonal.id, fmPersonalEvents, true);

    QList<CalendarEventRecord> fmWorkEvents;
    {
        CalendarEventRecord standup;
        standup.id = "demo_fm::cal::work::ev::standup";
        standup.accountId = fm.id;
        standup.calendarId = fmWork.id;
        standup.remoteId = "standup.ics";
        standup.uid = "demo-ev-standup@mailien.example";
        standup.title = "Engineering Standup";
        standup.location = "Huddle Room B";
        standup.description = "Daily sync on Wayland compositor polish, JMAP deltas, and CalDAV reliability.";
        standup.startMs = makeLocalMs(today, 9, 30);
        standup.endMs = makeLocalMs(today, 10, 0);
        standup.attendees = {
            {"Maya Lin", "maya.lin@fastmail.example", "ACCEPTED", "REQ-PARTICIPANT"},
            {"Soren Lindqvist", "soren@nordicstudio.example", "ACCEPTED", "REQ-PARTICIPANT"},
        };
        standup.rsvpStatus = "ACCEPTED";
        standup.reminderMinutes = 15;
        fmWorkEvents << finalizeEvent(standup);

        const QDateTime remAnchor(nowDt.date(), QTime(nowDt.time().hour(), nowDt.time().minute()), QTimeZone::LocalTime);
        const QDateTime remStart = remAnchor.addSecs(20 * 60);
        CalendarEventRecord upcoming;
        upcoming.id = "demo_fm::cal::work::ev::release_gate";
        upcoming.accountId = fm.id;
        upcoming.calendarId = fmWork.id;
        upcoming.remoteId = "release_gate.ics";
        upcoming.uid = "demo-ev-upcoming-reminder@mailien.example";
        upcoming.title = "1:1 with Soren — Release Gate";
        upcoming.location = "Signal Call";
        upcoming.description = "Final sign-off on v0.4 CalDAV/CardDAV integration and reminder testing.";
        upcoming.startMs = remStart.toMSecsSinceEpoch();
        upcoming.endMs = remStart.addSecs(30 * 60).toMSecsSinceEpoch();
        upcoming.attendees = {
            {"Maya Lin", "maya.lin@fastmail.example", "ACCEPTED", "REQ-PARTICIPANT"},
            {"Soren Lindqvist", "soren@nordicstudio.example", "ACCEPTED", "REQ-PARTICIPANT"},
        };
        upcoming.rsvpStatus = "ACCEPTED";
        upcoming.reminderMinutes = 30;
        fmWorkEvents << finalizeEvent(upcoming);

        CalendarEventRecord designSync;
        designSync.id = "demo_fm::cal::work::ev::design_sync";
        designSync.accountId = fm.id;
        designSync.calendarId = fmWork.id;
        designSync.remoteId = "design_sync.ics";
        designSync.uid = "demo-ev-weekly-design-sync@mailien.example";
        designSync.title = "Weekly Design Sync";
        designSync.location = "Design Studio / Meet";
        designSync.description = "Review Omarchy theme palettes, calendar grid density, and contact cards.";
        designSync.startMs = makeLocalMs(today.addDays(-14), 14, 0);
        designSync.endMs = makeLocalMs(today.addDays(-14), 15, 0);
        designSync.rrule = "FREQ=WEEKLY;COUNT=8";
        designSync.organizerName = "Clara Vance";
        designSync.organizerEmail = "clara@designworks.example";
        designSync.attendees = {
            {"Clara Vance", "clara@designworks.example", "ACCEPTED", "CHAIR"},
            {"Maya Lin", "maya.lin@fastmail.example", "ACCEPTED", "REQ-PARTICIPANT"},
            {"Soren Lindqvist", "soren@nordicstudio.example", "ACCEPTED", "REQ-PARTICIPANT"},
        };
        designSync.rsvpStatus = "ACCEPTED";
        designSync.reminderMinutes = 15;
        fmWorkEvents << finalizeEvent(designSync);

        CalendarEventRecord roadmapRsvp;
        roadmapRsvp.id = "demo_fm::cal::work::ev::roadmap_rsvp";
        roadmapRsvp.accountId = fm.id;
        roadmapRsvp.calendarId = fmWork.id;
        roadmapRsvp.remoteId = "roadmap_rsvp.ics";
        roadmapRsvp.uid = "demo-rsvp-roadmap-review@mailien.example";
        roadmapRsvp.title = "Q1 Product Roadmap Review";
        roadmapRsvp.location = "Boardroom North";
        roadmapRsvp.description = "Review Q1 priorities for offline CalDAV caching and desktop tray integration.";
        roadmapRsvp.startMs = makeLocalMs(today.addDays(1), 11, 0);
        roadmapRsvp.endMs = makeLocalMs(today.addDays(1), 12, 0);
        roadmapRsvp.organizerName = "Clara Vance";
        roadmapRsvp.organizerEmail = "clara@designworks.example";
        roadmapRsvp.attendees = {
            {"Clara Vance", "clara@designworks.example", "ACCEPTED", "CHAIR"},
            {"Maya Lin", "maya.lin@fastmail.example", "NEEDS-ACTION", "REQ-PARTICIPANT"},
            {"Devon Park", "devon@osscloud.example", "TENTATIVE", "OPT-PARTICIPANT"},
        };
        roadmapRsvp.rsvpStatus = "NEEDS-ACTION";
        roadmapRsvp.reminderMinutes = 15;
        fmWorkEvents << finalizeEvent(roadmapRsvp);
    }
    db->upsertCalendarEvents(fm.id, fmWork.id, fmWorkEvents, true);

    QList<CalendarEventRecord> gmPrimaryEvents;
    {
        CalendarEventRecord conf;
        conf.id = "demo_gm::cal::primary::ev::nordic_summit";
        conf.accountId = gm.id;
        conf.calendarId = gmPrimary.id;
        conf.remoteId = "nordic_summit";
        conf.uid = "demo-ev-conference@mailien.example";
        conf.title = "Nordic Open Source Summit";
        conf.location = "Copenhagen Bella Center";
        conf.description = "All-day Linux desktop, Wayland, and open protocols summit.";
        conf.allDay = true;
        conf.startMs = makeAllDayMs(today.addDays(1));
        conf.endMs = makeAllDayMs(today.addDays(2));
        conf.reminderMinutes = 60;
        gmPrimaryEvents << finalizeEvent(conf);

        CalendarEventRecord officeHours;
        officeHours.id = "demo_gm::cal::primary::ev::oss_office_hours";
        officeHours.accountId = gm.id;
        officeHours.calendarId = gmPrimary.id;
        officeHours.remoteId = "oss_office_hours";
        officeHours.uid = "demo-ev-oss-office-hours@mailien.example";
        officeHours.title = "OSS Maintainer Office Hours";
        officeHours.location = "Meet / Jitsi";
        officeHours.description = "Review Gmail Desktop OAuth scopes and People API pagination.";
        officeHours.startMs = makeLocalMs(today.addDays(4), 16, 0);
        officeHours.endMs = makeLocalMs(today.addDays(4), 17, 0);
        officeHours.attendees = {
            {"Maya Projects", "maya.projects@gmail.example", "ACCEPTED", "CHAIR"},
            {"Devon Park", "devon@osscloud.example", "ACCEPTED", "REQ-PARTICIPANT"},
        };
        officeHours.rsvpStatus = "ACCEPTED";
        officeHours.reminderMinutes = 15;
        gmPrimaryEvents << finalizeEvent(officeHours);
    }
    db->upsertCalendarEvents(gm.id, gmPrimary.id, gmPrimaryEvents, true);

    QList<CalendarEventRecord> gmHolidayEvents;
    {
        CalendarEventRecord hol;
        hol.id = "demo_gm::cal::holidays::ev::observance";
        hol.accountId = gm.id;
        hol.calendarId = gmHolidays.id;
        hol.remoteId = "us_observance";
        hol.uid = "demo-ev-us-holiday@mailien.example";
        hol.title = "US Winter Observance";
        hol.location = "United States";
        hol.description = "Public holiday calendar (read-only).";
        hol.allDay = true;
        hol.startMs = makeAllDayMs(today.addDays(5));
        hol.endMs = makeAllDayMs(today.addDays(6));
        gmHolidayEvents << finalizeEvent(hol);
    }
    db->upsertCalendarEvents(gm.id, gmHolidays.id, gmHolidayEvents, true);

    // Address Books & 6 realistic contacts
    AddressBookRecord fmBook{"demo_fm::ab::contacts", fm.id, "contacts", "Fastmail Contacts", "ab_ctag_fm1", false, true};
    db->upsertAddressBooks(fm.id, {fmBook}, true);

    AddressBookRecord gmBook{"demo_gm::ab::google-contacts", gm.id, "google-contacts", "Google Contacts", "ab_ctag_gm1", false, true};
    db->upsertAddressBooks(gm.id, {gmBook}, true);

    auto finalizeContact = [&](ContactRecord c) -> ContactRecord {
        c.updatedAt = now;
        c.rawVcard = QString::fromUtf8(VCardCodec::serializeVcard(c));
        return c;
    };

    QList<ContactRecord> fmContacts;
    {
        ContactRecord soren;
        soren.id = "demo_fm::c::soren";
        soren.accountId = fm.id;
        soren.addressBookId = fmBook.id;
        soren.remoteId = "soren.vcf";
        soren.uid = "demo-contact-soren";
        soren.displayName = "Soren Lindqvist";
        soren.givenName = "Soren";
        soren.familyName = "Lindqvist";
        soren.emails = {{"work", "soren@nordicstudio.example", true}};
        soren.phones = {{"mobile", "+45 31 44 82 10", true}};
        soren.organization = "Nordic Studio";
        soren.title = "Principal Systems Engineer";
        soren.birthday = "1989-04-17";
        soren.notes = "Leads Hyprland & Wayland compositor QA for Omarchy releases.";
        fmContacts << finalizeContact(soren);

        ContactRecord clara;
        clara.id = "demo_fm::c::clara";
        clara.accountId = fm.id;
        clara.addressBookId = fmBook.id;
        clara.remoteId = "clara.vcf";
        clara.uid = "demo-contact-clara";
        clara.displayName = "Clara Vance";
        clara.givenName = "Clara";
        clara.familyName = "Vance";
        clara.emails = {
            {"work", "clara@designworks.example", true},
            {"home", "clara.vance@gmail.example", false},
        };
        clara.phones = {{"mobile", "+1 415 555 0142", true}};
        clara.organization = "DesignWorks";
        clara.title = "Staff Product Designer";
        clara.birthday = "1991-09-03";
        clara.notes = "Collaborates on Mailien typography, theme contrast, and Nordic Summit travel.";
        fmContacts << finalizeContact(clara);

        ContactRecord maya;
        maya.id = "demo_fm::c::maya";
        maya.accountId = fm.id;
        maya.addressBookId = fmBook.id;
        maya.remoteId = "maya.vcf";
        maya.uid = "demo-contact-maya";
        maya.displayName = "Maya Lin";
        maya.givenName = "Maya";
        maya.familyName = "Lin";
        maya.emails = {
            {"work", "maya.lin@fastmail.example", true},
            {"other", "team@fastmail.example", false},
        };
        maya.phones = {{"mobile", "+1 415 555 0198", true}};
        maya.organization = "Mailien";
        maya.title = "Product Lead";
        maya.birthday = "1992-11-22";
        maya.notes = "Primary Fastmail & Omarchy workstation profile.";
        fmContacts << finalizeContact(maya);

        ContactRecord astrid;
        astrid.id = "demo_fm::c::astrid";
        astrid.accountId = fm.id;
        astrid.addressBookId = fmBook.id;
        astrid.remoteId = "astrid.vcf";
        astrid.uid = "demo-contact-astrid";
        astrid.displayName = "Astrid Holm";
        astrid.givenName = "Astrid";
        astrid.familyName = "Holm";
        astrid.emails = {{"work", "astrid@cphinfra.example", true}};
        astrid.phones = {{"work", "+45 28 91 04 55", true}};
        astrid.organization = "CPH Infra";
        astrid.title = "Infrastructure Lead";
        astrid.birthday = "1990-01-29";
        astrid.notes = "CalDAV and CardDAV federation testing partner in Copenhagen.";
        fmContacts << finalizeContact(astrid);
    }
    db->upsertContacts(fm.id, fmBook.id, fmContacts, true);

    QList<ContactRecord> gmContacts;
    {
        ContactRecord devon;
        devon.id = "demo_gm::c::devon";
        devon.accountId = gm.id;
        devon.addressBookId = gmBook.id;
        devon.remoteId = "people/c1001";
        devon.uid = "people/c1001";
        devon.displayName = "Devon Park";
        devon.givenName = "Devon";
        devon.familyName = "Park";
        devon.emails = {{"work", "devon@osscloud.example", true}};
        devon.phones = {{"mobile", "+1 206 555 0175", true}};
        devon.organization = "OSS Cloud";
        devon.title = "Security & OAuth Architect";
        devon.birthday = "1987-06-14";
        devon.notes = "Maintainer contact for Gmail Desktop OAuth scopes & Google People API.";
        gmContacts << finalizeContact(devon);

        ContactRecord liam;
        liam.id = "demo_gm::c::liam";
        liam.accountId = gm.id;
        liam.addressBookId = gmBook.id;
        liam.remoteId = "people/c1002";
        liam.uid = "people/c1002";
        liam.displayName = "Liam Chen";
        liam.givenName = "Liam";
        liam.familyName = "Chen";
        liam.emails = {{"work", "liam.chen@compute.example", true}};
        liam.phones = {{"work", "+1 650 555 0163", true}};
        liam.organization = "Compute Runners";
        liam.title = "Engineering Manager";
        liam.birthday = "1988-08-11";
        liam.notes = "Build infrastructure & CI runner billing contact.";
        gmContacts << finalizeContact(liam);
    }
    db->upsertContacts(gm.id, gmBook.id, gmContacts, true);
}
