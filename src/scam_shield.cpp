#include "scam_shield.h"
#include "cloud_client.h"
#include "desktop_integration.h"
#include "html_sanitizer.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <vector>

namespace {

constexpr const char *kSecretAccountId = "_mailien_scam_shield";

QString emailDomain(const QString &email) {
    const int at = email.lastIndexOf('@');
    if (at < 0)
        return {};
    return email.mid(at + 1).trimmed().toLower();
}

QString emailLocalPart(const QString &email) {
    const int at = email.lastIndexOf('@');
    if (at < 0)
        return email.trimmed().toLower();
    return email.left(at).trimmed().toLower();
}

bool isFreeWebmailDomain(const QString &domain) {
    static const QSet<QString> kFree = {
        QStringLiteral("gmail.com"), QStringLiteral("googlemail.com"),
        QStringLiteral("yahoo.com"), QStringLiteral("ymail.com"),
        QStringLiteral("hotmail.com"), QStringLiteral("outlook.com"),
        QStringLiteral("live.com"), QStringLiteral("msn.com"),
        QStringLiteral("aol.com"), QStringLiteral("icloud.com"),
        QStringLiteral("me.com"), QStringLiteral("proton.me"),
        QStringLiteral("protonmail.com"), QStringLiteral("gmx.com"),
        QStringLiteral("mail.com")};
    return kFree.contains(domain.toLower());
}

QString normalizeAlphaNum(const QString &s) {
    QString out;
    out.reserve(s.size());
    for (QChar ch : s.toLower()) {
        if (ch.isLetterOrNumber())
            out.append(ch);
    }
    return out;
}

int levenshteinDistance(const QString &a, const QString &b) {
    const int n = a.size();
    const int m = b.size();
    if (n == 0)
        return m;
    if (m == 0)
        return n;
    std::vector<int> prev(m + 1), cur(m + 1);
    for (int j = 0; j <= m; ++j)
        prev[j] = j;
    for (int i = 1; i <= n; ++i) {
        cur[0] = i;
        for (int j = 1; j <= m; ++j) {
            const int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, cur);
    }
    return prev[m];
}

bool isLookalikeEmail(const QString &incomingEmail, const QString &knownEmail) {
    const QString incNorm = incomingEmail.trimmed().toLower();
    const QString knownNorm = knownEmail.trimmed().toLower();
    if (incNorm.isEmpty() || knownNorm.isEmpty() || incNorm == knownNorm)
        return false;

    const QString incLocal = normalizeAlphaNum(emailLocalPart(incNorm));
    const QString knownLocal = normalizeAlphaNum(emailLocalPart(knownNorm));
    if (incLocal.size() < 4 || knownLocal.size() < 4)
        return false;

    // Exact match after stripping punctuation (e.g. "ready-4" vs "ready4", "j.smith" vs "jsmith")
    if (incLocal == knownLocal)
        return true;

    // Tiny edit distance on a non-trivial local-part (e.g. "ready4" vs "ready44")
    if (incLocal.size() >= 5 && knownLocal.size() >= 5
        && std::abs(incLocal.size() - knownLocal.size()) <= 2
        && levenshteinDistance(incLocal, knownLocal) <= 1) {
        return true;
    }
    return false;
}

QString registrableHost(const QString &host) {
    const QStringList parts = host.trimmed().toLower().split('.', Qt::SkipEmptyParts);
    if (parts.size() >= 2)
        return parts[parts.size() - 2] + QLatin1Char('.') + parts[parts.size() - 1];
    return host.trimmed().toLower();
}

QStringList detectDeceptiveLinks(const QString &html, QStringList *extractedHostsOut = nullptr) {
    QStringList warnings;
    if (html.isEmpty())
        return warnings;
    static const QRegularExpression anchorRe(
        QStringLiteral("<a\\b[^>]*href\\s*=\\s*[\"']([^\"']+)[\"'][^>]*>(.*?)</a>"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression tagStripRe(QStringLiteral("<[^>]+>"));
    static const QRegularExpression visibleUrlRe(
        QStringLiteral("(?:https?://)?([a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9-]{2,})+)"),
        QRegularExpression::CaseInsensitiveOption);

    QSet<QString> seenHosts;
    auto it = anchorRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        const QUrl hrefUrl(m.captured(1).trimmed());
        if (!hrefUrl.isValid() || (hrefUrl.scheme() != "http" && hrefUrl.scheme() != "https"))
            continue;
        const QString hrefHost = hrefUrl.host().toLower();
        if (hrefHost.isEmpty())
            continue;
        if (extractedHostsOut && !seenHosts.contains(hrefHost)) {
            seenHosts.insert(hrefHost);
            if (extractedHostsOut->size() < 15)
                extractedHostsOut->append(hrefHost);
        }

        QString visible = m.captured(2);
        visible.remove(tagStripRe);
        visible = visible.trimmed();
        if (visible.contains(QLatin1String("http://"), Qt::CaseInsensitive)
            || visible.contains(QLatin1String("https://"), Qt::CaseInsensitive)
            || visible.contains(QLatin1String("www."), Qt::CaseInsensitive)) {
            const auto vm = visibleUrlRe.match(visible);
            if (vm.hasMatch()) {
                const QString visHost = vm.captured(1).toLower();
                if (!visHost.isEmpty() && registrableHost(visHost) != registrableHost(hrefHost)) {
                    warnings << QStringLiteral("Deceptive link: text shows '%1' but links to '%2'.")
                                    .arg(visHost, hrefHost);
                    if (warnings.size() >= 3)
                        break;
                }
            }
        }
    }
    return warnings;
}

QString extractJsonObjectFromText(const QString &raw) {
    QString trimmed = raw.trimmed();
    if (trimmed.startsWith(QLatin1String("```"))) {
        const int firstNl = trimmed.indexOf('\n');
        if (firstNl > 0)
            trimmed = trimmed.mid(firstNl + 1);
        const int endFence = trimmed.lastIndexOf(QLatin1String("```"));
        if (endFence >= 0)
            trimmed = trimmed.left(endFence);
        trimmed = trimmed.trimmed();
    }
    const int firstBrace = trimmed.indexOf('{');
    const int lastBrace = trimmed.lastIndexOf('}');
    if (firstBrace >= 0 && lastBrace > firstBrace)
        return trimmed.mid(firstBrace, lastBrace - firstBrace + 1);
    return trimmed;
}

QString normalizeVerdict(const QString &v) {
    const QString low = v.trimmed().toLower();
    if (low == QLatin1String("likely_scam") || low == QLatin1String("scam") || low == QLatin1String("high"))
        return QStringLiteral("likely_scam");
    if (low == QLatin1String("suspicious") || low == QLatin1String("medium") || low == QLatin1String("caution"))
        return QStringLiteral("suspicious");
    return QStringLiteral("safe");
}

} // namespace

ScamShield::ScamShield(DbStore *db, SecretStore *secrets, SyncEngine *syncEngine,
                       bool demoMode, QObject *parent, CloudClient *cloudClient)
    : QObject(parent), m_db(db), m_secrets(secrets), m_syncEngine(syncEngine),
      m_cloudClient(cloudClient), m_demoMode(demoMode) {
    loadConfig();
}

void ScamShield::setCloudClient(CloudClient *client) {
    if (m_cloudClient == client)
        return;
    m_cloudClient = client;
    emit configChanged();
}

QString ScamShield::defaultModelForProvider(const QString &provider) {
    const QString p = provider.trimmed().toLower();
    if (p == QLatin1String("mailien_cloud"))
        return QStringLiteral("gemini-2.5-flash");
    if (p == QLatin1String("openai"))
        return QStringLiteral("gpt-4o-mini");
    if (p == QLatin1String("openrouter"))
        return QStringLiteral("google/gemini-2.5-flash");
    if (p == QLatin1String("anthropic"))
        return QStringLiteral("claude-haiku-4-5");
    if (p == QLatin1String("custom"))
        return QStringLiteral("llama3.2");
    return QStringLiteral("gemini-2.5-flash");
}

QString ScamShield::defaultBaseUrlForProvider(const QString &provider) {
    const QString p = provider.trimmed().toLower();
    if (p == QLatin1String("mailien_cloud"))
        return QString::fromLatin1(CloudClient::kDefaultBaseUrl);
    if (p == QLatin1String("openai"))
        return QStringLiteral("https://api.openai.com/v1");
    if (p == QLatin1String("openrouter"))
        return QStringLiteral("https://openrouter.ai/api/v1");
    if (p == QLatin1String("anthropic"))
        return QStringLiteral("https://api.anthropic.com/v1");
    if (p == QLatin1String("custom"))
        return QStringLiteral("http://127.0.0.1:11434/v1");
    return QStringLiteral("https://generativelanguage.googleapis.com/v1beta");
}

void ScamShield::loadConfig() {
    ScamShieldConfig cfg;
    if (m_db) {
        cfg.enabled = m_db->setting(QStringLiteral("scam_shield_enabled"), QStringLiteral("1")) == QLatin1String("1");
        cfg.autoLabelEnabled = m_db->setting(QStringLiteral("scam_shield_auto_label"), QStringLiteral("1")) == QLatin1String("1");
        cfg.autoLabelName = m_db->setting(QStringLiteral("scam_shield_label_name"), QStringLiteral("Scam Check")).trimmed();
        if (cfg.autoLabelName.isEmpty())
            cfg.autoLabelName = QStringLiteral("Scam Check");
        cfg.desktopNotifications = m_db->setting(QStringLiteral("scam_shield_notifications"), QStringLiteral("1")) == QLatin1String("1");
        cfg.aiEnabled = m_db->setting(QStringLiteral("scam_shield_ai_enabled"), QStringLiteral("0")) == QLatin1String("1");
        cfg.aiProvider = m_db->setting(QStringLiteral("scam_shield_ai_provider"), QStringLiteral("gemini")).trimmed().toLower();
        if (cfg.aiProvider.isEmpty())
            cfg.aiProvider = QStringLiteral("gemini");
        cfg.aiModel = m_db->setting(QStringLiteral("scam_shield_ai_model"), defaultModelForProvider(cfg.aiProvider)).trimmed();
        cfg.aiBaseUrl = m_db->setting(QStringLiteral("scam_shield_ai_base_url"), QString()).trimmed();
    } else {
        cfg.aiModel = defaultModelForProvider(cfg.aiProvider);
    }
    m_config = cfg;
}

void ScamShield::setConfig(const ScamShieldConfig &cfg) {
    m_config = cfg;
    if (m_config.autoLabelName.trimmed().isEmpty())
        m_config.autoLabelName = QStringLiteral("Scam Check");
    if (m_config.aiProvider.trimmed().isEmpty())
        m_config.aiProvider = QStringLiteral("gemini");
    if (m_config.aiModel.trimmed().isEmpty())
        m_config.aiModel = defaultModelForProvider(m_config.aiProvider);

    if (m_db) {
        m_db->setSetting(QStringLiteral("scam_shield_enabled"), m_config.enabled ? QStringLiteral("1") : QStringLiteral("0"));
        m_db->setSetting(QStringLiteral("scam_shield_auto_label"), m_config.autoLabelEnabled ? QStringLiteral("1") : QStringLiteral("0"));
        m_db->setSetting(QStringLiteral("scam_shield_label_name"), m_config.autoLabelName);
        m_db->setSetting(QStringLiteral("scam_shield_notifications"), m_config.desktopNotifications ? QStringLiteral("1") : QStringLiteral("0"));
        m_db->setSetting(QStringLiteral("scam_shield_ai_enabled"), m_config.aiEnabled ? QStringLiteral("1") : QStringLiteral("0"));
        m_db->setSetting(QStringLiteral("scam_shield_ai_provider"), m_config.aiProvider);
        m_db->setSetting(QStringLiteral("scam_shield_ai_model"), m_config.aiModel);
        m_db->setSetting(QStringLiteral("scam_shield_ai_base_url"), m_config.aiBaseUrl);
    }
    emit configChanged();
}

QString ScamShield::loadApiKey(const QString &provider) const {
    const QString p = provider.trimmed().isEmpty() ? m_config.aiProvider : provider.trimmed().toLower();
    const QString kind = QStringLiteral("api_key_") + p;
    if (m_secrets) {
        const QString s = m_secrets->loadSecret(QString::fromLatin1(kSecretAccountId), kind).trimmed();
        if (!s.isEmpty())
            return s;
    }
    if (m_db)
        return m_db->setting(QStringLiteral("scam_shield_") + kind).trimmed();
    return {};
}

bool ScamShield::saveApiKey(const QString &apiKey, const QString &provider) {
    const QString p = provider.trimmed().isEmpty() ? m_config.aiProvider : provider.trimmed().toLower();
    const QString kind = QStringLiteral("api_key_") + p;
    const QString trimmed = apiKey.trimmed();
    bool ok = false;
    if (trimmed.isEmpty()) {
        if (m_secrets)
            m_secrets->deleteSecret(QString::fromLatin1(kSecretAccountId), kind);
        if (m_db)
            m_db->setSetting(QStringLiteral("scam_shield_") + kind, {});
        ok = true;
    } else {
        if (m_secrets)
            ok = m_secrets->storeSecret(QString::fromLatin1(kSecretAccountId), kind, trimmed);
        if (!ok && m_db)
            ok = m_db->setSetting(QStringLiteral("scam_shield_") + kind, trimmed);
        else if (ok && m_db)
            m_db->setSetting(QStringLiteral("scam_shield_") + kind, {});
    }
    emit configChanged();
    return ok;
}

bool ScamShield::hasApiKey(const QString &provider) const {
    return !loadApiKey(provider).isEmpty();
}

bool ScamShield::isOwnAddress(const QString &email) const {
    if (!m_db || email.trimmed().isEmpty())
        return false;
    const QString norm = email.trimmed().toLower();
    for (const auto &acc : m_db->accounts()) {
        if (acc.email.trimmed().compare(norm, Qt::CaseInsensitive) == 0
            || m_db->accountDisplayEmail(acc).trimmed().compare(norm, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    for (const auto &id : m_db->allIdentities()) {
        if (id.email.trimmed().compare(norm, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

ScamAssessmentRecord ScamShield::analyzeMessageLocal(const MessageRecord &msg) const {
    ScamAssessmentRecord rec;
    rec.messageId = msg.id;
    rec.threadId = msg.threadId;
    rec.accountId = msg.accountId;
    rec.riskLevel = QStringLiteral("safe");
    rec.score = 0;
    rec.checkedAt = QDateTime::currentMSecsSinceEpoch();

    if (!m_db || msg.id.isEmpty() || msg.isDraft)
        return rec;

    const QString fromEmail = msg.fromEmail.trimmed().toLower();
    const QString fromName = msg.fromName.trimmed();
    if (fromEmail.isEmpty() || isOwnAddress(fromEmail))
        return rec;

    if (m_db->isScamSenderTrusted(fromEmail))
        return rec;

    if (m_db->scamAssessment(msg.id).userVerdict == QLatin1String("safe")) {
        rec.userVerdict = QStringLiteral("safe");
        return rec;
    }

    int score = 0;
    QStringList reasons;

    const QString fromDom = emailDomain(fromEmail);
    const bool established = m_db->hasSentReplyTo(fromEmail);

    // 1. Contact / Correspondent display-name & lookalike email impersonation check
    bool impersonationDetected = false;
    if (fromName.size() >= 3) {
        const QStringList knownEmails = m_db->knownEmailsForDisplayName(fromName);
        if (!knownEmails.isEmpty() && !knownEmails.contains(fromEmail)) {
            impersonationDetected = true;
            bool lookalike = false;
            QString matchedKnown = knownEmails.first();
            for (const QString &ke : knownEmails) {
                if (isLookalikeEmail(fromEmail, ke)) {
                    lookalike = true;
                    matchedKnown = ke;
                    break;
                }
            }
            if (lookalike) {
                score += 70;
                reasons << QStringLiteral("Possible impersonation: '%1' normally emails from %2, but this arrived from a lookalike address (%3).")
                               .arg(fromName, matchedKnown, fromEmail);
            } else {
                score += 55;
                reasons << QStringLiteral("Display name matches known contact '%1' (%2), but this email came from a different address (%3).")
                               .arg(fromName, matchedKnown, fromEmail);
            }
        }
    }

    // Even if display name didn't match exactly, check lookalike local-part against known contacts/correspondents
    if (!impersonationDetected && !established) {
        for (const auto &known : m_db->allKnownContactsAndCorrespondents()) {
            if (isLookalikeEmail(fromEmail, known.email)) {
                impersonationDetected = true;
                score += 50;
                const QString label = known.name.isEmpty() ? known.email : QStringLiteral("%1 (%2)").arg(known.name, known.email);
                reasons << QStringLiteral("Sender address '%1' closely resembles known contact %2.")
                               .arg(fromEmail, label);
                break;
            }
        }
    }

    // 2. Email Authentication & Header Signals (SPF/DKIM/DMARC, Reply-To mismatch, Punycode)
    const QString auth = msg.authResults.toLower();
    if (!auth.isEmpty()) {
        if (auth.contains(QLatin1String("dmarc=fail"))) {
            score += 30;
            reasons << QStringLiteral("Failed DMARC sender authentication.");
        }
        if (auth.contains(QLatin1String("spf=fail")) || auth.contains(QLatin1String("spf=softfail"))) {
            score += 20;
            reasons << QStringLiteral("Failed SPF domain verification.");
        }
        if (auth.contains(QLatin1String("dkim=fail"))) {
            score += 20;
            reasons << QStringLiteral("Failed DKIM cryptographic signature check.");
        }
    }

    const QString replyTo = msg.replyToEmail.trimmed().toLower();
    if (!replyTo.isEmpty() && replyTo != fromEmail) {
        const QString replyDom = emailDomain(replyTo);
        if (!replyDom.isEmpty() && registrableHost(replyDom) != registrableHost(fromDom)) {
            if (isFreeWebmailDomain(replyDom) && !isFreeWebmailDomain(fromDom)) {
                score += 35;
                reasons << QStringLiteral("Reply-To redirects to a free webmail address (%1) different from sender domain (%2).")
                               .arg(replyTo, fromDom);
            } else if (!established) {
                score += 20;
                reasons << QStringLiteral("Reply-To address (%1) differs from sender (%2).")
                               .arg(replyTo, fromEmail);
            }
        }
    }

    if (fromDom.contains(QLatin1String("xn--"))) {
        score += 35;
        reasons << QStringLiteral("Sender domain uses Punycode/internationalized lookalike encoding (%1).").arg(fromDom);
    }

    // 3. Content & Social-Engineering Signals
    QString plain = !msg.bodyText.trimmed().isEmpty()
                        ? msg.bodyText
                        : HtmlSanitizer::htmlToPlainText(msg.bodyHtml);
    // Strip quoted reply history so old thread quotes don't repeatedly re-trigger on benign replies
    const int quoteIdx = plain.indexOf(QRegularExpression(QStringLiteral("\nOn .+ wrote:\n")));
    if (quoteIdx > 0)
        plain = plain.left(quoteIdx);
    const QString combined = (msg.subject + QLatin1Char('\n') + plain).toLower();

    static const QRegularExpression giftCardRe(
        QStringLiteral("\\b(apple gift card|gift voucher|gift card|steam card|google play card|itunes card|razor gold|target gift card|scratch off|gift card code|denomination)\\b"),
        QRegularExpression::CaseInsensitiveOption);
    if (giftCardRe.match(combined).hasMatch()) {
        score += established ? 20 : 40;
        reasons << QStringLiteral("Requests or discusses gift cards / vouchers (common scam pattern).");
    }

    static const QRegularExpression wireCryptoRe(
        QStringLiteral("\\b(wire transfer|western union|moneygram|send bitcoin|crypto wallet|usdt|urgent payment|overdue invoice|bank routing number)\\b"),
        QRegularExpression::CaseInsensitiveOption);
    if (wireCryptoRe.match(combined).hasMatch() && !established) {
        score += 25;
        reasons << QStringLiteral("Contains urgent wire transfer, crypto, or payment request language from an unestablished sender.");
    }

    static const QRegularExpression urgencySecrecyRe(
        QStringLiteral("\\b(please kindly|kindly let me know|kindly keep me|quick favor|discreet favor|do not call|don't call|in a meeting right now|keep this confidential|account will be suspended|verify your account immediately|unusual login activity)\\b"),
        QRegularExpression::CaseInsensitiveOption);
    if (urgencySecrecyRe.match(combined).hasMatch()) {
        const int pts = (established && !impersonationDetected) ? 8 : 20;
        score += pts;
        if (pts >= 15)
            reasons << QStringLiteral("Uses common social-engineering urgency or phrasing cues.");
    }

    // 4. Deceptive HTML Links (visible URL domain != href target domain)
    const QStringList linkWarnings = detectDeceptiveLinks(msg.bodyHtml);
    if (!linkWarnings.isEmpty()) {
        score += 45;
        reasons << linkWarnings;
    }

    rec.score = std::clamp(score, 0, 100);
    rec.reasons = reasons;
    if (rec.score >= 60)
        rec.riskLevel = QStringLiteral("likely_scam");
    else if (rec.score >= 25)
        rec.riskLevel = QStringLiteral("suspicious");
    else
        rec.riskLevel = QStringLiteral("safe");
    return rec;
}

bool ScamShield::hasAiCredentials() const {
    const QString p = m_config.aiProvider.trimmed().toLower();
    if (!m_testEndpointOverride.isEmpty())
        return true;
    if (p == QLatin1String("mailien_cloud"))
        return m_cloudClient && m_cloudClient->isSignedIn();
    if (p == QLatin1String("custom"))
        return true;
    return hasApiKey(p);
}

void ScamShield::scanRecentUnassessed(int limit) {
    if (!m_db || !m_config.enabled)
        return;
    const auto msgs = m_db->unassessedRecentInboundMessages(limit);
    for (const auto &msg : msgs) {
        const ScamAssessmentRecord existing = m_db->scamAssessment(msg.id);
        if (existing.userVerdict == QLatin1String("safe"))
            continue;

        ScamAssessmentRecord rec = analyzeMessageLocal(msg);
        m_db->upsertScamAssessment(rec);
        if (rec.isFlagged())
            emit assessmentUpdated(msg.threadId);

        // Multi-machine duplicate-AI guard: if another device already applied the configured
        // Scam Shield server label (default "Scam Check"), keep the local heuristic assessment
        // and UI signal, but skip automatic AI escalation and redundant add_label mutations.
        if (hasAutoLabel(msg))
            continue;

        const bool canUseAi = m_config.aiEnabled && hasAiCredentials();
        if (canUseAi && rec.score >= m_config.aiEscalationThreshold && !m_inFlightAi.contains(msg.id)) {
            runAiVerification(msg, rec, [this, msg](const ScamAssessmentRecord &merged, const QString &) {
                maybeApplyAutoLabelAndNotify(msg, merged);
            }, false);
        } else {
            maybeApplyAutoLabelAndNotify(msg, rec);
        }
    }
}

void ScamShield::checkMessage(const QString &messageId, bool forceAi,
                              std::function<void(const ScamAssessmentRecord &, const QString &)> cb) {
    if (!m_db || messageId.isEmpty()) {
        if (cb)
            cb({}, QStringLiteral("Message not found."));
        return;
    }
    const MessageRecord msg = m_db->message(messageId);
    if (msg.id.isEmpty()) {
        if (cb)
            cb({}, QStringLiteral("Message not found."));
        return;
    }

    const ScamAssessmentRecord existing = m_db->scamAssessment(msg.id);
    if (!forceAi && existing.userVerdict == QLatin1String("safe")) {
        if (cb)
            cb(existing, {});
        return;
    }

    ScamAssessmentRecord rec = analyzeMessageLocal(msg);
    // Preserve previous user verdict when not manually forcing AI, and never strip user_verdict == "safe".
    if (existing.userVerdict == QLatin1String("safe") || (!forceAi && !existing.userVerdict.isEmpty()))
        rec.userVerdict = existing.userVerdict;
    m_db->upsertScamAssessment(rec);
    emit assessmentUpdated(msg.threadId);

    const bool canUseAi = (forceAi || m_config.aiEnabled) && hasAiCredentials();
    if (forceAi && !canUseAi) {
        maybeApplyAutoLabelAndNotify(msg, rec);
        const QString errMsg = (m_config.aiProvider.trimmed().toLower() == QLatin1String("mailien_cloud"))
                                   ? QStringLiteral("Sign in to Mailien Cloud in Settings -> Mailien Pro to use managed AI.")
                                   : QStringLiteral("No AI API key configured in Settings -> Scam Shield.");
        if (cb)
            cb(rec, errMsg);
        return;
    }
    if (canUseAi && (forceAi || rec.score >= m_config.aiEscalationThreshold)) {
        runAiVerification(msg, rec, [this, msg, cb = std::move(cb)](const ScamAssessmentRecord &merged, const QString &err) mutable {
            maybeApplyAutoLabelAndNotify(msg, merged);
            if (cb)
                cb(merged, err);
        }, forceAi);
        return;
    }

    maybeApplyAutoLabelAndNotify(msg, rec);
    if (cb)
        cb(rec, {});
}

void ScamShield::checkThread(const QString &threadId, bool forceAi,
                             std::function<void(const ScamAssessmentRecord &, const QString &)> cb) {
    if (!m_db || threadId.isEmpty()) {
        if (cb)
            cb({}, QStringLiteral("Thread not found."));
        return;
    }
    const auto msgs = m_db->threadMessages(threadId);
    MessageRecord target;
    for (int i = msgs.size() - 1; i >= 0; --i) {
        const auto &m = msgs.at(i);
        if (!m.isDraft && !isOwnAddress(m.fromEmail)) {
            target = m;
            break;
        }
    }
    if (target.id.isEmpty() && !msgs.isEmpty())
        target = msgs.last();
    if (target.id.isEmpty()) {
        if (cb)
            cb({}, QStringLiteral("Thread has no messages."));
        return;
    }
    checkMessage(target.id, forceAi, std::move(cb));
}

void ScamShield::applyAiVerdictAndPersist(const MessageRecord &msg,
                                          const ScamAssessmentRecord &localRec,
                                          const QString &provider,
                                          const QJsonObject &parsed,
                                          std::function<void(const ScamAssessmentRecord &, const QString &)> cb) {
    if (parsed.isEmpty() || !parsed.contains(QStringLiteral("verdict"))) {
        if (cb)
            cb(localRec, QStringLiteral("Could not parse structured verdict from AI response."));
        return;
    }

    ScamAssessmentRecord merged = localRec;
    merged.aiVerdict = normalizeVerdict(parsed.value(QStringLiteral("verdict")).toString());
    merged.aiSummary = parsed.value(QStringLiteral("summary")).toString().trimmed();
    merged.aiProvider = provider;
    merged.checkedAt = QDateTime::currentMSecsSinceEpoch();

    for (const auto &rf : parsed.value(QStringLiteral("red_flags")).toArray()) {
        const QString flag = rf.toString().trimmed();
        if (!flag.isEmpty() && !merged.reasons.contains(flag))
            merged.reasons << flag;
    }
    if (merged.aiVerdict == QLatin1String("likely_scam"))
        merged.score = std::max(merged.score, 85);
    else if (merged.aiVerdict == QLatin1String("suspicious"))
        merged.score = std::max(merged.score, 45);
    else if (merged.aiVerdict == QLatin1String("safe") && merged.score < 60)
        merged.riskLevel = QStringLiteral("safe");

    if (m_db)
        m_db->upsertScamAssessment(merged);
    emit assessmentUpdated(msg.threadId);
    if (cb)
        cb(merged, {});
}

void ScamShield::runAiVerification(const MessageRecord &msg, const ScamAssessmentRecord &localRec,
                                   std::function<void(const ScamAssessmentRecord &, const QString &)> cb,
                                   bool forceFresh) {
    const QString provider = m_config.aiProvider.trimmed().toLower();
    const QString model = m_config.aiModel.trimmed().isEmpty() ? defaultModelForProvider(provider) : m_config.aiModel.trimmed();
    const QString apiKey = loadApiKey(provider);

    if (provider == QLatin1String("mailien_cloud")) {
        if ((!m_cloudClient || !m_cloudClient->isSignedIn()) && m_testEndpointOverride.isEmpty()) {
            if (cb)
                cb(localRec, QStringLiteral("Mailien Cloud account is not signed in."));
            return;
        }
    } else if (provider != QLatin1String("custom") && apiKey.isEmpty() && m_testEndpointOverride.isEmpty()) {
        if (cb)
            cb(localRec, QStringLiteral("AI API key is not configured."));
        return;
    }

    m_inFlightAi.insert(msg.id);

    // Build compact, sanitized prompt with Mailien's local trust graph context
    QStringList linkHosts;
    detectDeceptiveLinks(msg.bodyHtml, &linkHosts);
    QString plainBody = !msg.bodyText.trimmed().isEmpty()
                            ? msg.bodyText
                            : HtmlSanitizer::htmlToPlainText(msg.bodyHtml);
    if (plainBody.size() > 3500)
        plainBody = plainBody.left(3500) + QStringLiteral("\n...[truncated]");

    QJsonObject contextObj;
    contextObj["from_name"] = msg.fromName;
    contextObj["from_email"] = msg.fromEmail;
    contextObj["reply_to"] = msg.replyToEmail;
    contextObj["return_path"] = msg.returnPath;
    contextObj["auth_results"] = msg.authResults;
    contextObj["subject"] = msg.subject;
    contextObj["is_established_correspondent"] = m_db ? m_db->hasSentReplyTo(msg.fromEmail) : false;
    if (m_db && !msg.fromName.trimmed().isEmpty()) {
        QJsonArray knownArr;
        for (const QString &ke : m_db->knownEmailsForDisplayName(msg.fromName))
            knownArr.append(ke);
        if (!knownArr.isEmpty())
            contextObj["known_contact_emails_for_display_name"] = knownArr;
    }
    QJsonArray localFlags;
    for (const QString &r : localRec.reasons)
        localFlags.append(r);
    contextObj["local_heuristic_score"] = localRec.score;
    contextObj["local_heuristic_flags"] = localFlags;
    if (!linkHosts.isEmpty()) {
        QJsonArray hArr;
        for (const QString &h : linkHosts)
            hArr.append(h);
        contextObj["link_hosts"] = hArr;
    }
    contextObj["body_text"] = plainBody;

    if (provider == QLatin1String("mailien_cloud")) {
        const QString uid = m_cloudClient ? m_cloudClient->userId() : QString();
        const QString msgKey = msg.rfcMessageId.trimmed().isEmpty() ? msg.id : msg.rfcMessageId.trimmed();
        const QByteArray digest = QCryptographicHash::hash((uid + QLatin1Char(':') + msgKey).toUtf8(),
                                                         QCryptographicHash::Sha256).toHex();
        const QString fingerprint = QStringLiteral("sha256:") + QString::fromLatin1(digest);

        QJsonObject cloudPayload;
        cloudPayload.insert(QStringLiteral("message_fingerprint"), fingerprint);
        cloudPayload.insert(QStringLiteral("force_fresh"), forceFresh);
        cloudPayload.insert(QStringLiteral("context"), contextObj);

        QPointer<ScamShield> self(this);
        if (m_testEndpointOverride.isEmpty() && m_cloudClient && m_cloudClient->isSignedIn()) {
            m_cloudClient->scamCheck(cloudPayload, [this, self, msg, localRec, provider, cb = std::move(cb)](bool ok, const QJsonObject &root, const CloudScamQuota &, const CloudApiError &apiErr) mutable {
                if (!self)
                    return;
                m_inFlightAi.remove(msg.id);
                if (!ok) {
                    QString err;
                    if (apiErr.httpStatus == 402) {
                        err = QStringLiteral("Mailien Pro subscription inactive (HTTP 402): %1").arg(apiErr.message);
                    } else if (apiErr.httpStatus == 429) {
                        err = QStringLiteral("Mailien Pro AI quota limit reached (HTTP 429): %1").arg(apiErr.message);
                    } else {
                        err = QStringLiteral("Mailien Cloud AI check failed (HTTP %1): %2")
                                  .arg(apiErr.httpStatus)
                                  .arg(apiErr.message);
                    }
                    if (cb)
                        cb(localRec, err);
                    return;
                }
                applyAiVerdictAndPersist(msg, localRec, provider, root, std::move(cb));
            });
            return;
        }

        // Direct test endpoint override path for mailien_cloud
        QNetworkRequest cloudReq{QUrl(m_testEndpointOverride)};
        cloudReq.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        cloudReq.setTransferTimeout(25000);
        cloudReq.setRawHeader("X-Mailien-Version", MAILIEN_VERSION);
        if (m_cloudClient) {
            if (!m_cloudClient->deviceId().isEmpty())
                cloudReq.setRawHeader("X-Device-Id", m_cloudClient->deviceId().toUtf8());
            if (!m_cloudClient->accessToken().isEmpty())
                cloudReq.setRawHeader("Authorization", QByteArray("Bearer ") + m_cloudClient->accessToken().toUtf8());
        }
        const QByteArray cloudBytes = QJsonDocument(cloudPayload).toJson(QJsonDocument::Compact);
        QNetworkReply *reply = m_nam.post(cloudReq, cloudBytes);
        connect(reply, &QNetworkReply::finished, this, [this, self, reply, msg, localRec, provider, cb = std::move(cb)]() mutable {
            const int httpCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            const QNetworkReply::NetworkError netErr = reply->error();
            const QString netErrStr = reply->errorString();
            reply->deleteLater();
            if (!self)
                return;
            m_inFlightAi.remove(msg.id);

            const QJsonObject root = QJsonDocument::fromJson(raw).object();
            if (netErr != QNetworkReply::NoError || httpCode >= 400) {
                const QJsonObject errObj = root.value(QStringLiteral("error")).toObject();
                const QString detail = errObj.value(QStringLiteral("message")).toString(netErrStr);
                const QString err = QStringLiteral("Mailien Cloud AI check failed (HTTP %1): %2")
                                        .arg(httpCode)
                                        .arg(detail);
                if (cb)
                    cb(localRec, err);
                return;
            }
            applyAiVerdictAndPersist(msg, localRec, provider, root, std::move(cb));
        });
        return;
    }

    const QString systemPrompt = QStringLiteral(
        "You are Mailien Scam Shield, an email security analyst. Analyze the email metadata, local contact-match context, "
        "and message text for phishing, impersonation, gift-card/wire fraud, or account-takeover scams. "
        "Distinguish true scams (e.g., lookalike sender impersonating a known contact asking for gift cards/money/credentials) "
        "from normal friendly or business emails. "
        "Respond ONLY with a valid JSON object matching this exact schema: "
        "{\"verdict\": \"safe\" | \"suspicious\" | \"likely_scam\", \"confidence\": 0.0-1.0, "
        "\"red_flags\": [\"short bullet\"], \"summary\": \"1-2 plain-English sentences explaining why.\"}");

    const QString userPrompt = QString::fromUtf8(QJsonDocument(contextObj).toJson(QJsonDocument::Compact));

    QNetworkRequest req;
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setTransferTimeout(25000);
    QByteArray payload;

    if (provider == QLatin1String("gemini")) {
        QString urlStr = m_testEndpointOverride;
        if (urlStr.isEmpty()) {
            const QString base = m_config.aiBaseUrl.trimmed().isEmpty()
                                     ? defaultBaseUrlForProvider(provider)
                                     : m_config.aiBaseUrl.trimmed();
            urlStr = QStringLiteral("%1/models/%2:generateContent").arg(base, model);
        }
        QUrl url(urlStr);
        QUrlQuery q(url);
        if (!apiKey.isEmpty())
            q.addQueryItem(QStringLiteral("key"), apiKey);
        url.setQuery(q);
        req.setUrl(url);

        QJsonObject body;
        body["systemInstruction"] = QJsonObject{
            {QStringLiteral("parts"), QJsonArray{QJsonObject{{QStringLiteral("text"), systemPrompt}}}}};
        body["contents"] = QJsonArray{
            QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                        {QStringLiteral("parts"), QJsonArray{QJsonObject{{QStringLiteral("text"), userPrompt}}}}}};
        body["generationConfig"] = QJsonObject{
            {QStringLiteral("temperature"), 0.1},
            {QStringLiteral("responseMimeType"), QStringLiteral("application/json")}};
        payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    } else if (provider == QLatin1String("anthropic")) {
        QString urlStr = m_testEndpointOverride;
        if (urlStr.isEmpty()) {
            const QString base = m_config.aiBaseUrl.trimmed().isEmpty()
                                     ? defaultBaseUrlForProvider(provider)
                                     : m_config.aiBaseUrl.trimmed();
            urlStr = base + QStringLiteral("/messages");
        }
        req.setUrl(QUrl(urlStr));
        req.setRawHeader("x-api-key", apiKey.toUtf8());
        req.setRawHeader("anthropic-version", "2023-06-01");

        QJsonObject body;
        body["model"] = model;
        body["max_tokens"] = 512;
        body["system"] = systemPrompt;
        body["messages"] = QJsonArray{
            QJsonObject{{QStringLiteral("role"), QStringLiteral("user")}, {QStringLiteral("content"), userPrompt}}};
        payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    } else {
        // OpenAI, OpenRouter, and Custom / Ollama (OpenAI-compatible /chat/completions)
        QString urlStr = m_testEndpointOverride;
        if (urlStr.isEmpty()) {
            QString base = m_config.aiBaseUrl.trimmed().isEmpty()
                               ? defaultBaseUrlForProvider(provider)
                               : m_config.aiBaseUrl.trimmed();
            while (base.endsWith('/'))
                base.chop(1);
            urlStr = base.endsWith(QLatin1String("/chat/completions"))
                         ? base
                         : (base + QStringLiteral("/chat/completions"));
        }
        req.setUrl(QUrl(urlStr));
        if (!apiKey.isEmpty())
            req.setRawHeader("Authorization", QByteArray("Bearer ") + apiKey.toUtf8());
        if (provider == QLatin1String("openrouter")) {
            req.setRawHeader("HTTP-Referer", "https://rheckart.github.io/mailien/");
            req.setRawHeader("X-Title", "Mailien Scam Shield");
        }

        QJsonObject body;
        body["model"] = model;
        body["temperature"] = 0.1;
        body["response_format"] = QJsonObject{{QStringLiteral("type"), QStringLiteral("json_object")}};
        body["messages"] = QJsonArray{
            QJsonObject{{QStringLiteral("role"), QStringLiteral("system")}, {QStringLiteral("content"), systemPrompt}},
            QJsonObject{{QStringLiteral("role"), QStringLiteral("user")}, {QStringLiteral("content"), userPrompt}}};
        payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    }

    QPointer<ScamShield> self(this);
    QNetworkReply *reply = m_nam.post(req, payload);
    connect(reply, &QNetworkReply::finished, this, [this, self, reply, msg, localRec, provider, cb = std::move(cb)]() mutable {
        reply->deleteLater();
        if (!self)
            return;
        m_inFlightAi.remove(msg.id);

        const int httpCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        if (reply->error() != QNetworkReply::NoError || httpCode >= 400) {
            const QString err = QStringLiteral("AI check failed (HTTP %1): %2")
                                    .arg(httpCode)
                                    .arg(reply->errorString());
            if (cb)
                cb(localRec, err);
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(raw).object();
        QString modelText;
        if (provider == QLatin1String("gemini")) {
            const auto cands = root.value(QStringLiteral("candidates")).toArray();
            if (!cands.isEmpty()) {
                const auto parts = cands.first().toObject().value(QStringLiteral("content")).toObject().value(QStringLiteral("parts")).toArray();
                if (!parts.isEmpty())
                    modelText = parts.first().toObject().value(QStringLiteral("text")).toString();
            }
        } else if (provider == QLatin1String("anthropic")) {
            const auto content = root.value(QStringLiteral("content")).toArray();
            if (!content.isEmpty())
                modelText = content.first().toObject().value(QStringLiteral("text")).toString();
        } else {
            const auto choices = root.value(QStringLiteral("choices")).toArray();
            if (!choices.isEmpty())
                modelText = choices.first().toObject().value(QStringLiteral("message")).toObject().value(QStringLiteral("content")).toString();
        }

        const QJsonObject parsed = QJsonDocument::fromJson(extractJsonObjectFromText(modelText).toUtf8()).object();
        applyAiVerdictAndPersist(msg, localRec, provider, parsed, std::move(cb));
    });
}

void ScamShield::testAiConnection(std::function<void(bool ok, const QString &message)> cb) {
    MessageRecord probe;
    probe.id = QStringLiteral("_scam_probe_");
    probe.threadId = QStringLiteral("_scam_probe_thread_");
    probe.fromName = QStringLiteral("Test Sender");
    probe.fromEmail = QStringLiteral("hello@example.com");
    probe.subject = QStringLiteral("Connection test");
    probe.bodyText = QStringLiteral("Hi, just confirming lunch tomorrow at noon. Thanks!");
    ScamAssessmentRecord local;
    local.messageId = probe.id;
    local.threadId = probe.threadId;
    local.riskLevel = QStringLiteral("safe");

    runAiVerification(probe, local, [cb = std::move(cb)](const ScamAssessmentRecord &merged, const QString &err) mutable {
        if (!err.isEmpty()) {
            if (cb)
                cb(false, err);
            return;
        }
        if (cb) {
            cb(true, QStringLiteral("Connected (%1) — verdict: %2")
                         .arg(merged.aiProvider, merged.aiVerdict.isEmpty() ? QStringLiteral("ok") : merged.aiVerdict));
        }
    }, true);
}

QString ScamShield::findAccountLabelRemoteId(const QString &accountId, const QString &labelName) const {
    if (!m_db || accountId.isEmpty() || labelName.trimmed().isEmpty())
        return {};
    const QString needle = labelName.trimmed();
    for (const auto &mb : m_db->mailboxes(accountId)) {
        if (mb.name.compare(needle, Qt::CaseInsensitive) == 0
            || mb.fullPath.compare(needle, Qt::CaseInsensitive) == 0) {
            return mb.remoteId;
        }
    }
    return {};
}

bool ScamShield::hasAutoLabel(const MessageRecord &msg) const {
    if (!m_db)
        return false;
    const QString labelName = m_config.autoLabelName.trimmed();
    if (labelName.isEmpty())
        return false;

    const QString remoteLabelId = findAccountLabelRemoteId(msg.accountId, labelName);
    auto matchesLabel = [&](const MailboxRecord &mb) {
        if (!remoteLabelId.isEmpty() && mb.remoteId == remoteLabelId)
            return true;
        return mb.name.compare(labelName, Qt::CaseInsensitive) == 0
               || mb.fullPath.compare(labelName, Qt::CaseInsensitive) == 0;
    };

    for (const auto &lb : msg.labels) {
        if (matchesLabel(lb))
            return true;
    }
    if (!remoteLabelId.isEmpty() && msg.remoteMailboxIds.contains(remoteLabelId))
        return true;
    if (!msg.threadId.isEmpty()) {
        for (const auto &lb : m_db->threadLabels(msg.threadId)) {
            if (matchesLabel(lb))
                return true;
        }
    }
    return false;
}

void ScamShield::maybeApplyAutoLabelAndNotify(const MessageRecord &msg, const ScamAssessmentRecord &rec) {
    if (!m_db || !rec.isFlagged())
        return;
    if (rec.userVerdict == QLatin1String("safe")
        || m_db->scamAssessment(msg.id).userVerdict == QLatin1String("safe")) {
        return;
    }

    const QString eff = rec.effectiveRiskLevel();
    const bool highRisk = (eff == QLatin1String("likely_scam")) || (rec.score >= 45);
    if (!highRisk)
        return;

    // Auto-apply server label (default "Scam Check") for mobile visibility when enabled.
    if (m_config.autoLabelEnabled && m_syncEngine && !m_config.autoLabelName.trimmed().isEmpty()) {
        const QString remoteLabelId = findAccountLabelRemoteId(msg.accountId, m_config.autoLabelName);
        if (!remoteLabelId.isEmpty() && !hasAutoLabel(msg))
            m_syncEngine->queueAndExecuteMutation(msg.threadId, QStringLiteral("add_label"), remoteLabelId);
    }

    if (m_config.desktopNotifications && eff == QLatin1String("likely_scam")) {
        const QString title = QStringLiteral("Scam Shield Alert: %1")
                                  .arg(msg.fromName.isEmpty() ? msg.fromEmail : msg.fromName);
        const QString body = !rec.aiSummary.isEmpty()
                                 ? rec.aiSummary
                                 : (!rec.reasons.isEmpty() ? rec.reasons.first() : msg.subject);
        DesktopIntegration::notifyNewMail(title, body);
    }
}

void ScamShield::maybeRemoveAutoLabel(const QString &threadId, const QString &accountId) {
    if (!m_db || !m_syncEngine || threadId.isEmpty() || accountId.isEmpty())
        return;
    const QString remoteLabelId = findAccountLabelRemoteId(accountId, m_config.autoLabelName);
    if (remoteLabelId.isEmpty())
        return;
    for (const auto &lb : m_db->threadLabels(threadId)) {
        if (lb.remoteId == remoteLabelId) {
            m_syncEngine->queueAndExecuteMutation(threadId, QStringLiteral("remove_label"), remoteLabelId);
            return;
        }
    }
}

void ScamShield::markThreadSafeAndTrust(const QString &threadId) {
    if (!m_db || threadId.isEmpty())
        return;
    const auto msgs = m_db->threadMessages(threadId);
    QString accountId;
    for (const auto &m : msgs) {
        accountId = m.accountId;
        if (!m.isDraft && !isOwnAddress(m.fromEmail) && !m.fromEmail.trimmed().isEmpty())
            m_db->trustScamSender(m.fromEmail);
        ScamAssessmentRecord rec = m_db->scamAssessment(m.id);
        if (rec.messageId.isEmpty()) {
            rec.messageId = m.id;
            rec.threadId = m.threadId;
            rec.accountId = m.accountId;
            rec.riskLevel = QStringLiteral("safe");
        }
        rec.userVerdict = QStringLiteral("safe");
        rec.checkedAt = QDateTime::currentMSecsSinceEpoch();
        m_db->upsertScamAssessment(rec);
    }
    maybeRemoveAutoLabel(threadId, accountId);
    emit trustedSendersChanged();
    emit assessmentUpdated(threadId);
}

void ScamShield::markThreadAsScam(const QString &threadId) {
    if (!m_db || threadId.isEmpty())
        return;
    const auto msgs = m_db->threadMessages(threadId);
    for (const auto &m : msgs) {
        if (m.isDraft || isOwnAddress(m.fromEmail))
            continue;
        m_db->untrustScamSender(m.fromEmail);
        ScamAssessmentRecord rec = m_db->scamAssessment(m.id);
        if (rec.messageId.isEmpty()) {
            rec.messageId = m.id;
            rec.threadId = m.threadId;
            rec.accountId = m.accountId;
        }
        rec.riskLevel = QStringLiteral("likely_scam");
        rec.userVerdict = QStringLiteral("scam");
        rec.score = std::max(rec.score, 90);
        rec.checkedAt = QDateTime::currentMSecsSinceEpoch();
        m_db->upsertScamAssessment(rec);
    }
    emit trustedSendersChanged();
    emit assessmentUpdated(threadId);
}

void ScamShield::removeTrustedSender(const QString &email) {
    if (!m_db)
        return;
    m_db->untrustScamSender(email);
    emit trustedSendersChanged();
}

QStringList ScamShield::trustedSenders() const {
    return m_db ? m_db->trustedScamSenders() : QStringList{};
}
