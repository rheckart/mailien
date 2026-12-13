# Mailien Cloud & Mailien Pro — Architecture & Deployment Blueprint

> **Status:** Implementation-ready blueprint (Tier 1 MVP + Tier 2 Roadmap)
> **Domain:** `caballus.tech` (`mailien.caballus.tech` landing page + billing pages, `mailien-api.caballus.tech` API)
> **Host Target:** Hostinger KVM2 VPS (2 vCPU, 8 GB RAM, 100 GB NVMe, Linux + Docker + Traefik + existing PostgreSQL)
> **Billing:** Existing Stripe account (new `Mailien Pro` product + scoped Portal config + Stripe Tax + filtered Webhooks)

---

## 1. Open-Core Boundary

Mailien desktop remains **100% MIT open-source** with zero crippled or paywalled local features. Mailien Pro monetizes only capabilities that require ongoing cloud compute, metered AI inference, or always-on infrastructure.

| Capability | Mailien Desktop (MIT — Free) | Mailien Pro — Tier 1 ($6/mo) | Mailien Pro+ — Tier 2 Roadmap ($10–$12/mo) |
| :--- | :---: | :---: | :---: |
| Fastmail (JMAP / CalDAV / CardDAV) & Gmail (OAuth / IMAP) direct sync | Full | Full | Full |
| Local Scam Shield heuristics (contacts, lookalikes, SPF/DKIM/DMARC, links) | Full | Full | Full |
| Scam Shield AI verification via BYOK (Gemini, OpenAI, OpenRouter, Anthropic, Ollama) | Full | Full | Full |
| Auto-labeling (`"Scam Check"`) + multi-machine duplicate-AI guard | Full | Full | Full |
| Local MCP server (28 tools, stdio UNIX socket + localhost HTTP) | Full | Full | Full |
| **Zero-setup Managed AI Scam Shield** (no API keys, automatic fallback) | — | Included (1,500 checks/mo) | Included (3,000 checks/mo) |
| **Encrypted Cross-Device State Sync** (trusted senders, image allowlist, verdicts, safe prefs) | — | Included (E2EE) | Included (E2EE) |
| **24/7 Background Scam Guardian** (labels mobile mail while desktop is closed) | — | — | Included |
| **Cloud Scheduled Send & Snooze** (runs when laptop is offline) | — | — | Included |
| **One-click Gmail OAuth** (verified Google app, CASA Tier 2) | — | — | Included |
| **Remote Hosted MCP** (OAuth 2.1 Streamable HTTP for mobile/cloud agents) | — | — | Included |

**Core Product Invariants:**
- Signing out or canceling Mailien Pro **never** disables local sync, local Scam Shield heuristics, BYOK AI, or local MCP.
- Tier 1 Cloud **never** receives, stores, or asks for Fastmail tokens, Gmail OAuth refresh tokens, IMAP passwords, or user BYOK API keys.

---

## 2. Tier 1 MVP Architecture (Zero-Email-Credentials Cloud)

Tier 1 keeps the trust boundary razor-thin: Mailien desktop talks directly to Fastmail and Gmail as it does today, and only contacts `mailien-api.caballus.tech` for (1) authentication/billing, (2) stateless AI scam verification on locally flagged messages, and (3) end-to-end encrypted state sync.

```mermaid
flowchart LR
    subgraph Desktop["Mailien Desktop (MIT C++ / Qt6 — Machine A & B)"]
        UI["ScamShield + Settings UI"]
        DB[("Local SQLite\nDbStore")]
        KEY[("OS Secret Service\nlibsecret")]
        E2EE["Client E2EE\nArgon2id + XChaCha20-Poly1305"]
    end

    subgraph Providers["Email Providers (Direct)"]
        FM["Fastmail JMAP/DAV"]
        GM["Gmail API / IMAP"]
    end

    subgraph VPS["Hostinger KVM2 VPS (Docker + Traefik + Existing Postgres)"]
        TR["Traefik v3\nTLS / HSTS / Rate Limit"]
        WEB["mailien-web\nStatic Landing + Billing Pages\nmailien.caballus.tech"]
        API["mailien-api\nGo or TS/Hono\nmailien-api.caballus.tech"]
        PG[("Existing PostgreSQL\nDedicated mailien_cloud DB\nNo Email Bodies")]
    end

    subgraph External["External APIs"]
        LLM["Gemini 2.5 Flash\nFallback: OpenRouter"]
        STR["Existing Stripe Account\nMailien Pro Product + Stripe Tax"]
        SMTP["Transactional SMTP\nResend / Postmark / Fastmail"]
    end

    Desktop <-->|Direct Sync| Providers
    UI -->|JWT + Sanitized Payload| TR
    DB <-->|export/mergeSyncableState| E2EE
    E2EE <-->|Ciphertext Blobs| TR
    TR --> WEB
    TR --> API
    API <--> PG
    API -->|Stateless Prompt, No Storage| LLM
    API <-->|Checkout / Portal / Webhooks| STR
    API -->|Magic Link + 6-Digit OTP| SMTP
```

### Recommended Implementation Stack
- **Landing & Billing Web (`mailien-web`):** Reuse this repo's existing `site/` and `assets/` (previously built for GitHub Pages) served directly on **`https://mailien.caballus.tech`** via a lightweight `nginx:alpine` container (~5–10 MB RAM) behind Traefik. Add `/pricing`, `/privacy`, `/terms`, and Stripe return pages (`/billing/success`, `/billing/cancel`, `/billing/done`) in the same static site. Keep the GitHub Pages Arch pacman repo (`https://rheckart.github.io/mailien/$arch`) working as-is (or optionally mirror `/x86_64` onto `mailien.caballus.tech`) and redirect `rheckart.github.io/mailien/` to `https://mailien.caballus.tech`.
- **API Service (`mailien-api`):** **Go 1.23+** (`go-chi/chi`, `jackc/pgx/v5`, `stripe/stripe-go/v81`, `lestrrat-go/jwx`). Compiles to a ~15 MB static binary consuming ~25–40 MB RAM at idle — ideal for sharing a KVM2 VPS. *(Alternative: TypeScript on Bun/Node + Hono + Drizzle if faster solo iteration is preferred; ~65–90 MB RAM.)*
- **Database:** **Reuse the existing PostgreSQL instance on your VPS** — no separate `postgres:16-alpine` container is needed. Create an isolated `mailien_cloud` database and a least-privilege `mailien_app` role restricted strictly to that database (requires PostgreSQL 14+; 16+ recommended). No Redis required for Tier 1; token-bucket rate limiting lives in-memory per process (or Traefik middleware) since KVM2 runs a single API replica.
- **Desktop Integration Points:**
  - `ScamShield`: Add `"mailien_cloud"` as an `aiProvider` option targeting `https://mailien-api.caballus.tech/v1/ai/scam-check` with `Authorization: Bearer <access_jwt>`.
  - `DbStore`: Connect `DbStore::exportSyncableState(sinceMs)` and `DbStore::mergeSyncableState(snapshot)` to a lightweight `CloudSyncManager` timer (push on local mutation debounced 5 s; pull on startup and every 5 min).
  - `SecretStore`: Store `mailien_cloud_refresh_token`, `mailien_cloud_access_token`, and the client-only `mailien_sync_master_key` in OS `libsecret` (never in SQLite `settings`).

### Authentication Flow (Linux/Omarchy-Friendly)
Desktop Linux apps often struggle with custom URI schemes (`mailien://`) across different compositors/browsers. Support **6-digit email OTP as primary** plus a clickable web link fallback:
1. User enters email in **Settings → Mailien Pro** → `POST /v1/auth/start`.
2. Server emails a **6-digit code** (valid 10 min, max 5 guesses) and a one-click web verification link.
3. User pastes the 6-digit code into Mailien → `POST /v1/auth/verify` with `device_id` (random UUID) and `device_name` (e.g., `omarchy-thinkpad`).
4. Server issues:
   - **Access JWT** (`EdDSA` / Ed25519, 15-minute TTL, claims: `sub`, `plan`, `status`, `entitled_until`, `jti`).
   - **Refresh Token** (32-byte random opaque token, 90-day sliding TTL, SHA-256 hashed in `refresh_tokens`, rotated on every refresh with reuse detection).

---

## 3. Exact HTTP API Specification

**Base URL:** `https://mailien-api.caballus.tech`
**Content-Type:** `application/json` (except `POST /v1/webhooks/stripe` which requires raw body bytes).

### Standard Headers & Error Envelope
- **Auth header:** `Authorization: Bearer <access_jwt>`
- **Client metadata:** `X-Mailien-Version: <semver>`, `X-Device-Id: <uuid>`
- **Quota/Rate headers (on AI endpoints):**
  - `X-Quota-Limit: 1500`
  - `X-Quota-Remaining: 1442`
  - `X-Quota-Reset: 1738368000` (epoch seconds)
- **Error envelope:**
  ```json
  {
    "error": {
      "code": "quota_exceeded",
      "message": "Monthly Mailien Pro AI check limit (1500) reached.",
      "retry_after_sec": 3600
    }
  }
  ```

### 3.1 Authentication (`/v1/auth/*`)

#### `POST /v1/auth/start`
Starts passwordless login or signup. Rate-limited to 5 requests/hour per email & IP.
- **Request:**
  ```json
  { "email": "user@example.com" }
  ```
- **Response (`202 Accepted`):**
  ```json
  {
    "challenge_id": "chg_01J...",
    "expires_in_sec": 600
  }
  ```

#### `POST /v1/auth/verify`
Exchanges the 6-digit OTP (or magic-link token) for session tokens.
- **Request:**
  ```json
  {
    "challenge_id": "chg_01J...",
    "code": "482913",
    "device_id": "7f3c8e2a-4c6c-4a0b-9f1b-6b6f93e7a112",
    "device_name": "rob-omarchy-desktop"
  }
  ```
- **Response (`200 OK`):**
  ```json
  {
    "access_token": "eyJhbGciOiJFZERTQSIs...",
    "expires_in_sec": 900,
    "refresh_token": "mlr_89a7f...",
    "user": {
      "id": "usr_01J...",
      "email": "user@example.com",
      "plan": "pro_monthly",
      "status": "active",
      "current_period_end": 1740873600,
      "grace_until": null
    }
  }
  ```

#### `POST /v1/auth/refresh`
Rotates the refresh token. Reuse of an already-rotated token revokes the token family (`401 token_reused`).
- **Request:** `{ "refresh_token": "mlr_89a7f...", "device_id": "..." }`
- **Response (`200 OK`):** Same shape as `/v1/auth/verify`.

#### `POST /v1/auth/logout` *(Auth required)*
- **Request:** `{ "refresh_token": "mlr_89a7f...", "all_devices": false }`
- **Response (`204 No Content`)**

#### `GET /v1/auth/me` *(Auth required)*
Returns current entitlement, monthly AI usage, and sync metadata so the desktop Settings UI stays fresh.
- **Response (`200 OK`):**
  ```json
  {
    "user": { "id": "usr_01J...", "email": "user@example.com" },
    "subscription": {
      "plan": "pro_monthly",
      "status": "active",
      "cancel_at_period_end": false,
      "current_period_end": 1740873600,
      "grace_until": null
    },
    "ai_usage": { "period": "2026-12", "used": 58, "limit": 1500 },
    "sync": { "latest_seq": 42, "key_version": 1, "snapshot_bytes": 4820 }
  }
  ```

---

### 3.2 Stateless AI Scam-Check Proxy (`POST /v1/ai/scam-check`) *(Auth + Active Pro required)*

Directly mirrors the sanitized `contextObj` built by `ScamShield::runAiVerification()` in `src/scam_shield.cpp` and returns the exact JSON verdict schema Mailien already parses.

- **Request:**
  ```json
  {
    "message_fingerprint": "sha256:9f86d081884c7d659a2feaa0c55ad015...",
    "force_fresh": false,
    "context": {
      "from_name": "Alex Rivera",
      "from_email": "alex.rivera.urgent@gmail.com",
      "reply_to": "",
      "return_path": "alex.rivera.urgent@gmail.com",
      "auth_results": "spf=pass dkim=pass dmarc=pass",
      "subject": "Quick favor?",
      "is_established_correspondent": false,
      "known_contact_emails_for_display_name": ["alex@company.com"],
      "local_heuristic_score": 75,
      "local_heuristic_flags": [
        "Display name matches known contact 'Alex Rivera' (alex@company.com), but this email came from a different address.",
        "Uses common social-engineering urgency or phrasing cues."
      ],
      "link_hosts": [],
      "body_text": "Hey, are you free right now? I'm stuck in a meeting and need Apple gift cards..."
    }
  }
  ```
- **Server-side validation:**
  - Reject payloads > 16 KB (`413 Payload Too Large`); truncate `body_text` defensively to 3,500 chars.
  - `message_fingerprint` is an optional client-computed `SHA-256(user_id + ":" + rfc_message_id)` used **only** for 24-hour multi-machine verdict deduplication (prevents double-charging if two laptops scan the same message within seconds before server labels propagate; bypass when `force_fresh: true`).
  - **Zero persistence of `context`:** never stored in Postgres, disk, or application logs.
- **Response (`200 OK`):**
  ```json
  {
    "verdict": "likely_scam",
    "confidence": 0.96,
    "red_flags": [
      "Sender impersonates known contact Alex Rivera from an unfamiliar Gmail address.",
      "Requests gift cards under secrecy/meeting urgency."
    ],
    "summary": "This message likely impersonates your contact Alex Rivera to solicit Apple gift cards from an unverified free webmail account.",
    "model": "gemini-2.5-flash",
    "cached": false,
    "usage": { "used": 59, "limit": 1500 }
  }
  ```
- **Error Statuses:**
  - `402 Payment Required` (`subscription_inactive`): Desktop falls back cleanly to local heuristics / BYOK.
  - `429 Too Many Requests` (`quota_exceeded` or `rate_limited`): Includes `Retry-After` header.
  - `502 Bad Gateway` (`upstream_ai_unavailable`): Triggered only if both primary (Gemini) and fallback (OpenRouter) fail.

---

### 3.3 Encrypted Cross-Device State Sync (`GET /v1/sync`, `POST /v1/sync`) *(Auth + Active Pro required)*

Aligned with `DbStore::exportSyncableState(sinceMs)` and `DbStore::mergeSyncableState(snapshot)`.

#### Plaintext Payload Contract (Encrypted Client-Side Before Upload)
```json
{
  "schema_version": 1,
  "exported_at": 1765574948000,
  "scam_trusted_senders": [
    { "sender_email": "billing@fastmail.com", "created_at": 1765500000000 }
  ],
  "remote_image_allowlist": [
    { "kind": "sender", "value": "newsletter@example.com", "created_at": 1765500100000 },
    { "kind": "thread", "value": "acc1:T9a8b7", "created_at": 1765500200000 }
  ],
  "scam_user_verdicts": [
    {
      "message_id": "acc1:M1234",
      "thread_id": "acc1:T5678",
      "account_id": "acc1",
      "user_verdict": "safe",
      "checked_at": 1765500300000
    }
  ],
  "preferences": {
    "theme_mode": "omarchy",
    "remote_images_default": "block",
    "notifications_enabled": "1",
    "keep_in_tray": "1",
    "event_reminders_enabled": "1",
    "calendar_dedupe_events": "1",
    "scam_shield_enabled": "1",
    "scam_shield_auto_label": "1",
    "scam_shield_label_name": "Scam Check",
    "scam_shield_notifications": "1",
    "scam_shield_ai_provider": "mailien_cloud",
    "scam_shield_ai_model": "gemini-2.5-flash",
    "mcp_allow_send": "0",
    "mcp_allow_permanent_delete": "0"
  }
}
```
> **Strict Exclusion Rule:** `preferences` is whitelisted to the 14 safe keys above. `mcp_http_token`, `scam_shield_api_key_*`, `scam_shield_ai_base_url`, OAuth tokens, and IMAP/JMAP credentials are **never** exported and are **rejected** by `DbStore::mergeSyncableState()`.

#### `GET /v1/sync?since_seq=<int>&include_snapshot=<bool>`
Fetches the latest compacted snapshot (when `since_seq=0` or `include_snapshot=true`) plus all subsequent encrypted deltas.
- **Response (`200 OK`):**
  ```json
  {
    "latest_seq": 42,
    "key_version": 1,
    "kdf_salt_b64": "k8x2P0...",
    "snapshot": {
      "seq": 40,
      "schema_version": 1,
      "key_version": 1,
      "alg": "xchacha20-poly1305",
      "nonce_b64": "9s8d7f...",
      "ciphertext_b64": "A3f9...",
      "updated_at": 1765574000000
    },
    "deltas": [
      {
        "seq": 41,
        "device_id": "7f3c8e2a-...",
        "schema_version": 1,
        "key_version": 1,
        "alg": "xchacha20-poly1305",
        "nonce_b64": "1a2b3c...",
        "ciphertext_b64": "B7e1...",
        "created_at": 1765574800000
      }
    ]
  }
  ```

#### `POST /v1/sync`
Appends an encrypted delta (default) or replaces the compacted snapshot (`kind: "snapshot"`). Uses optimistic concurrency via `base_seq`.
- **Request:**
  ```json
  {
    "kind": "delta",
    "base_seq": 42,
    "schema_version": 1,
    "key_version": 1,
    "kdf_salt_b64": "k8x2P0...",
    "alg": "xchacha20-poly1305",
    "nonce_b64": "4d5e6f...",
    "ciphertext_b64": "C9a0..."
  }
  ```
- **Limits:** Max 256 KB per delta, max 2 MB per snapshot.
- **Response (`200 OK`):**
  ```json
  { "new_seq": 43, "needs_compaction": false }
  ```
- **Conflict (`409 Conflict`):** Returned if `base_seq < latest_seq` for `kind: "snapshot"`, or if another device pushed `deltas` since `base_seq` (body includes missed `deltas` so client decrypts → calls `mergeSyncableState()` → retries with updated `base_seq`). Because `mergeSyncableState()` is timestamp-idempotent (LWW per record), delta merges are conflict-free.
- **Compaction:** When uncompacted deltas exceed 50 rows, the API sets `needs_compaction: true`; the next active client exports a full `exportSyncableState(0)` snapshot, uploads `kind: "snapshot"`, and the server prunes `sync_deltas WHERE seq <= snapshot.seq`.

#### `DELETE /v1/sync`
Wipes the user's `sync_snapshots` and `sync_deltas` rows (`204 No Content`) to support key reset / "Reset Cloud Sync Vault" if the Recovery Key is lost across all machines.

---

### 3.4 Billing & Health Endpoints

- **`POST /v1/billing/checkout`** *(Auth required)*
  - Request: `{ "plan": "pro_monthly" | "pro_annual" }`
  - Response (`200 OK`): `{ "checkout_url": "https://checkout.stripe.com/c/pay/cs_live_..." }`
- **`POST /v1/billing/portal`** *(Auth required)*
  - Request: `{}`
  - Response (`200 OK`): `{ "portal_url": "https://billing.stripe.com/p/session/..." }`
- **`POST /v1/webhooks/stripe`** *(Public, verified via `Stripe-Signature` header)*
  - Response (`200 OK`): `{ "received": true }`
- **`GET /healthz`** *(Public — liveness)* → `200 { "ok": true }`
- **`GET /readyz`** *(Public — checks Postgres ping)* → `200 { "ok": true, "db": "up" }`

---

## 4. PostgreSQL Schema (Reusing Existing VPS PostgreSQL)

> **Privacy Invariant:** This database stores **zero** email bodies, **zero** email subjects/headers, **zero** Fastmail/Gmail credentials, and **zero** plaintext sync records.

### 4.1 One-Time Database & Role Provisioning on Existing Postgres

Run once as the Postgres superuser on your existing VPS database (works identically whether Postgres runs on the host or inside an existing Docker container) to isolate `mailien_cloud` from Caballus and any other databases:

```sql
CREATE ROLE mailien_app WITH LOGIN PASSWORD '<generate-32-byte-hex>'
  NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT;

CREATE DATABASE mailien_cloud OWNER mailien_app;
REVOKE ALL ON DATABASE mailien_cloud FROM PUBLIC;
GRANT CONNECT ON DATABASE mailien_cloud TO mailien_app;

\c mailien_cloud
CREATE EXTENSION IF NOT EXISTS citext;
CREATE EXTENSION IF NOT EXISTS pgcrypto;
```

### 4.2 Schema (`mailien_cloud`, PostgreSQL 14+)

```sql
-- Run connected to mailien_cloud as mailien_app (extensions installed above)

-- 1. Accounts
CREATE TABLE users (
    id                 UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    email              CITEXT NOT NULL UNIQUE,
    stripe_customer_id TEXT UNIQUE,
    created_at         TIMESTAMPTZ NOT NULL DEFAULT now(),
    deleted_at         TIMESTAMPTZ
);

-- 2. Passwordless Magic-Link / 6-Digit OTP Challenges (short-lived, purged hourly)
CREATE TABLE auth_challenges (
    id            UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    email         CITEXT NOT NULL,
    code_hash     BYTEA NOT NULL,          -- SHA-256 of 6-digit OTP
    token_hash    BYTEA NOT NULL UNIQUE,   -- SHA-256 of magic-link token
    attempts      SMALLINT NOT NULL DEFAULT 0,
    expires_at    TIMESTAMPTZ NOT NULL,
    consumed_at   TIMESTAMPTZ,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX idx_auth_challenges_email ON auth_challenges (email, created_at DESC);

-- 3. Rotating Device Refresh Tokens
CREATE TABLE refresh_tokens (
    id           UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    user_id      UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    family_id    UUID NOT NULL,
    device_id    UUID NOT NULL,
    device_name  TEXT NOT NULL DEFAULT '',
    token_hash   BYTEA NOT NULL UNIQUE,    -- SHA-256 of opaque refresh token
    expires_at   TIMESTAMPTZ NOT NULL,
    revoked_at   TIMESTAMPTZ,
    replaced_by  UUID REFERENCES refresh_tokens(id),
    last_used_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX idx_refresh_user_active ON refresh_tokens (user_id) WHERE revoked_at IS NULL;

-- 4. Stripe Subscriptions & Entitlements
CREATE TABLE subscriptions (
    user_id                UUID PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
    stripe_subscription_id TEXT UNIQUE,
    stripe_price_id        TEXT,
    plan_tier              TEXT NOT NULL DEFAULT 'free',      -- 'free' | 'pro_monthly' | 'pro_annual'
    status                 TEXT NOT NULL DEFAULT 'inactive',  -- 'active' | 'trialing' | 'past_due' | 'canceled' | 'unpaid' | 'inactive'
    current_period_start   TIMESTAMPTZ,
    current_period_end     TIMESTAMPTZ,
    cancel_at_period_end   BOOLEAN NOT NULL DEFAULT false,
    grace_until            TIMESTAMPTZ,                       -- set to period_end + 7 days on past_due
    updated_at             TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- 5. Stripe Webhook Idempotency Log
CREATE TABLE stripe_events (
    event_id     TEXT PRIMARY KEY,
    event_type   TEXT NOT NULL,
    processed_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- 6. E2EE Sync — Latest Compacted Snapshot (1 row per user)
CREATE TABLE sync_snapshots (
    user_id        UUID PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
    seq            BIGINT NOT NULL DEFAULT 0,
    schema_version SMALLINT NOT NULL DEFAULT 1,
    key_version    SMALLINT NOT NULL DEFAULT 1,
    kdf_salt       BYTEA NOT NULL,         -- 16-byte random Argon2id salt (non-secret)
    alg            TEXT NOT NULL DEFAULT 'xchacha20-poly1305',
    nonce          BYTEA NOT NULL,
    ciphertext     BYTEA NOT NULL,
    size_bytes     INTEGER NOT NULL,
    updated_at     TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- 7. E2EE Sync — Append-Only Encrypted Deltas (pruned after snapshot compaction)
CREATE TABLE sync_deltas (
    seq            BIGSERIAL PRIMARY KEY,
    user_id        UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    device_id      UUID NOT NULL,
    schema_version SMALLINT NOT NULL DEFAULT 1,
    key_version    SMALLINT NOT NULL DEFAULT 1,
    alg            TEXT NOT NULL DEFAULT 'xchacha20-poly1305',
    nonce          BYTEA NOT NULL,
    ciphertext     BYTEA NOT NULL,
    size_bytes     INTEGER NOT NULL,
    created_at     TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX idx_sync_deltas_user_seq ON sync_deltas (user_id, seq ASC);

-- 8. Monthly AI Usage Metering (Aggregated Counters Only — Zero Message Content)
CREATE TABLE ai_usage_monthly (
    user_id                UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    period_ym              CHAR(7) NOT NULL,                  -- e.g. '2026-12'
    requests_count         INTEGER NOT NULL DEFAULT 0,
    input_tokens           BIGINT NOT NULL DEFAULT 0,
    output_tokens          BIGINT NOT NULL DEFAULT 0,
    estimated_cost_microusd BIGINT NOT NULL DEFAULT 0,
    updated_at             TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (user_id, period_ym)
);

-- 9. Short-TTL Multi-Machine AI Verdict Dedupe Cache (24h TTL, Verdict JSON Only — Zero Email Text)
CREATE TABLE ai_verdict_cache (
    user_id             UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    message_fingerprint TEXT NOT NULL,
    verdict_json        JSONB NOT NULL,                       -- only {verdict, confidence, red_flags, summary, model}
    expires_at          TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (user_id, message_fingerprint)
);
CREATE INDEX idx_ai_verdict_cache_exp ON ai_verdict_cache (expires_at);
```

**Maintenance Jobs (in-process cron goroutine):**
- Hourly: `DELETE FROM auth_challenges WHERE expires_at < now() - interval '1 day';`
- Hourly: `DELETE FROM ai_verdict_cache WHERE expires_at < now();`
- Daily: `DELETE FROM stripe_events WHERE processed_at < now() - interval '90 days';`

---

## 5. Stripe Integration Blueprint (Existing Stripe Account)

Add **Mailien Pro** as a new Product inside your **existing Stripe account** (Lemon Squeezy was acquired by Stripe, so going direct with your existing Stripe account avoids extra intermediaries and keeps billing in one place) with **Stripe Tax** enabled for automatic global VAT/GST/sales tax calculation and collection.

Because this Stripe account is shared with your static websites, isolate Mailien cleanly using three guardrails:
1. **Product/Subscription Metadata Tag:** Tag the `Mailien Pro` product, prices, and Checkout sessions with `metadata: { app: "mailien" }`.
2. **Filtered Dedicated Webhook:** Create a Mailien-only webhook endpoint (`https://mailien-api.caballus.tech/v1/webhooks/stripe`) and ignore any event whose price ID or `metadata.app` does not belong to Mailien (returning `200 OK` without writing to `mailien_cloud`).
3. **Scoped Customer Portal Configuration:** Create a Mailien-specific Billing Portal configuration (`STRIPE_PORTAL_CONFIG_ID=bpc_...`) rather than modifying the account-wide default portal, so static-website products never appear inside Mailien's portal and vice versa.

### 5.1 Products & Prices
Inside your existing Stripe Dashboard, create one new Stripe Product (`Mailien Pro`, tax code `txcd_10103001` — Software as a Service / personal use, statement descriptor suffix `MAILIEN PRO`, metadata `app=mailien`):
- **`STRIPE_PRICE_PRO_MONTHLY`**: `$6.00 USD / month` (recurring monthly)
- **`STRIPE_PRICE_PRO_ANNUAL`**: `$58.00 USD / year` (~20% discount; also cuts Stripe fixed `$0.30` transaction fees by 12×)

### 5.2 Checkout Session (`POST /v1/billing/checkout`)
- Reuse existing `users.stripe_customer_id`, or create a Stripe Customer first (`email`, `metadata: { app: "mailien", user_id }`) and persist `stripe_customer_id` to avoid duplicate customers.
- Parameters:
  - `mode: "subscription"`
  - `customer: user.stripe_customer_id`
  - `line_items: [{ price: priceId, quantity: 1 }]`
  - `automatic_tax: { enabled: true }`
  - `customer_update: { address: "auto", name: "auto" }` (required by Stripe Tax)
  - `tax_id_collection: { enabled: true }` (EU VAT / business invoices)
  - `allow_promotion_codes: true`
  - `client_reference_id: user.id`
  - `metadata: { app: "mailien", user_id: user.id }`
  - `subscription_data: { metadata: { app: "mailien", user_id: user.id }, description: "Mailien Pro" }`
  - `success_url: "https://mailien.caballus.tech/billing/success?session_id={CHECKOUT_SESSION_ID}"`
  - `cancel_url: "https://mailien.caballus.tech/billing/cancel"`
- Desktop opens `checkout_url` via `QDesktopServices::openUrl()` and polls `GET /v1/auth/me` (backoff 3s → 10s, max 5 min) until `status == "active"`.

### 5.3 Dedicated Customer Portal Configuration (`POST /v1/billing/portal`)
Create a Mailien-specific portal configuration via Stripe API (`POST /v1/billing_portal/configurations`) or Dashboard and save its ID as `STRIPE_PORTAL_CONFIG_ID` (`bpc_...`), passing `configuration: STRIPE_PORTAL_CONFIG_ID` on every `billingPortal.sessions.create()` call:
- Scoped strictly to `Mailien Pro` (`STRIPE_PRICE_PRO_MONTHLY` and `STRIPE_PRICE_PRO_ANNUAL`, proration enabled)
- Cancel / resume subscription at period end
- Update payment method & billing address
- Download VAT-compliant PDF invoices
- `business_profile.headline: "Manage your Mailien Pro subscription"`
- `return_url: "https://mailien.caballus.tech/billing/done"`

### 5.4 Webhook Verification & State Machine (`POST /v1/webhooks/stripe`)
1. Read raw request body bytes (max 1 MB).
2. Verify `Stripe-Signature` header using `STRIPE_WEBHOOK_SECRET` with 300 s timestamp tolerance. Reject invalid signatures with `400`.
3. **App-scope filter (shared Stripe account guard):** Inspect `metadata.app == "mailien"` (or check whether subscription/invoice line items match `STRIPE_PRICE_PRO_MONTHLY` / `STRIPE_PRICE_PRO_ANNUAL`). If the event belongs to one of your other static-website products, immediately return `200 { "received": true, "ignored": true }` without recording or mutating anything.
4. Inside a single PostgreSQL transaction:
   - `INSERT INTO stripe_events (event_id, event_type) VALUES ($1, $2) ON CONFLICT DO NOTHING;` — if 0 rows affected, immediately return `200` (idempotent).
   - Handle events:
     - `checkout.session.completed`: Link `stripe_customer_id` and `stripe_subscription_id` to `user_id`; mark `active`.
     - `customer.subscription.created` / `updated`: Upsert `plan_tier`, `status`, `current_period_start`, `current_period_end`, `cancel_at_period_end`. If `status == 'active'`, clear `grace_until = NULL`.
     - `invoice.paid`: Confirm `status = 'active'`, clear `grace_until = NULL`.
     - `invoice.payment_failed`: Set `status = 'past_due'` and `grace_until = GREATEST(COALESCE(current_period_end, now()), now()) + interval '7 days'`.
     - `customer.subscription.deleted`: Set `status = 'canceled'`, `grace_until = NULL`.

### 5.5 Entitlement & Grace Period Rules
| Subscription State | AI Scam-Check Proxy | Encrypted Sync | Desktop UX |
| :--- | :--- | :--- | :--- |
| `active` / `trialing` | Allowed (up to quota) | Read + Write | Green "Pro Active" badge |
| `past_due` & `now() < grace_until` | Allowed (7-day grace) | Read + Write | Amber banner: *"Payment failed — update card in Billing Portal"* |
| `canceled` / `unpaid` / past grace | `402` (auto-fallback to local/BYOK) | **Read-only for 30 days**, then archived | Local Mailien keeps working normally; prompt to renew or switch to BYOK |

---

## 6. Ready-to-Use Hostinger KVM2 VPS Deployment

Designed to drop cleanly alongside your existing Docker, Traefik, and PostgreSQL setup on the Hostinger KVM2 VPS under `caballus.tech` — serving **both** the self-hosted landing page (`https://mailien.caballus.tech`) and the API (`https://mailien-api.caballus.tech`).

### 6.1 DNS, Landing Page & Existing Postgres Wiring
- **DNS A / AAAA records:**
  - `mailien.caballus.tech` → Hostinger KVM2 public IP (self-hosted landing page + `/privacy`, `/terms`, `/billing/success|cancel|done`)
  - `mailien-api.caballus.tech` → Hostinger KVM2 public IP (Mailien Pro API)
- **Landing page (`mailien-web`) — Reuse existing GitHub Pages site:**
  - Sync this repository's `site/` and `assets/` directories directly to `/opt/mailien-cloud/web/` (via `rsync`/GitHub Action on push to `main`), keeping `site/index.html` as the single source of truth instead of maintaining two separate sites.
  - Add static `/billing/success/index.html`, `/billing/cancel/index.html`, `/billing/done/index.html`, `/privacy/index.html`, and `/terms/index.html` pages under `site/`.
  - **Arch pacman repo compatibility:** Keep `https://rheckart.github.io/mailien/$arch` serving the pacman database so existing Arch/Omarchy users keep receiving `pacman -Syu` updates seamlessly (and optionally sync `x86_64/` to `/opt/mailien-cloud/web/x86_64/` later if you want `Server = https://mailien.caballus.tech/$arch` too). Replace or redirect the root GitHub Pages `index.html` with a `<meta http-equiv="refresh" content="0;url=https://mailien.caballus.tech/">` + `<link rel="canonical">` so all web traffic lands on `mailien.caballus.tech`.
- **Connecting to your existing PostgreSQL server (no separate Alpine container needed):**
  - **Case A — Existing Postgres is a Docker container** (e.g., `caballus-postgres` on network `postgres-net`): attach `mailien-api` to that existing external Docker network and set `DATABASE_URL=postgres://mailien_app:<pw>@caballus-postgres:5432/mailien_cloud?sslmode=disable`.
  - **Case B — Existing Postgres runs natively on the VPS host:** keep `extra_hosts: ["host.docker.internal:host-gateway"]` in `docker-compose.yml` below, allow the Docker bridge subnet (`172.16.0.0/12`) in `/etc/postgresql/*/main/pg_hba.conf` using `scram-sha-256`, ensure `listen_addresses` includes the Docker bridge IP (never `0.0.0.0` unless firewalled), and set `DATABASE_URL=postgres://mailien_app:<pw>@host.docker.internal:5432/mailien_cloud?sslmode=prefer`.
- **Existing Traefik network:** Assumed external network `traefik` and Let's Encrypt resolver `letsencrypt` below (adjust names to match `docker network ls` on your VPS).

### 6.2 `docker-compose.yml` (`/opt/mailien-cloud/docker-compose.yml`)

```yaml
services:
  mailien-web:
    image: nginx:1.27-alpine
    container_name: mailien-web
    restart: unless-stopped
    read_only: true
    security_opt:
      - no-new-privileges:true
    tmpfs:
      - /var/cache/nginx:size=16M
      - /var/run:size=4M
    volumes:
      # Populated directly from this repo's site/ and assets/ directories
      - ./web:/usr/share/nginx/html:ro
    deploy:
      resources:
        limits:
          cpus: "0.25"
          memory: 32M
    networks:
      - traefik
    labels:
      - "traefik.enable=true"
      - "traefik.docker.network=traefik"
      - "traefik.http.routers.mailien-web.rule=Host(`mailien.caballus.tech`)"
      - "traefik.http.routers.mailien-web.entrypoints=websecure"
      - "traefik.http.routers.mailien-web.tls=true"
      - "traefik.http.routers.mailien-web.tls.certresolver=letsencrypt"
      - "traefik.http.routers.mailien-web.middlewares=mailien-web-headers@docker"
      - "traefik.http.services.mailien-web.loadbalancer.server.port=80"
      - "traefik.http.middlewares.mailien-web-headers.headers.stsSeconds=31536000"
      - "traefik.http.middlewares.mailien-web-headers.headers.stsIncludeSubdomains=true"
      - "traefik.http.middlewares.mailien-web-headers.headers.contentTypeNosniff=true"
      - "traefik.http.middlewares.mailien-web-headers.headers.frameDeny=true"
      - "traefik.http.middlewares.mailien-web-headers.headers.referrerPolicy=strict-origin-when-cross-origin"

  mailien-api:
    image: ghcr.io/rheckart/mailien-cloud-api:latest
    container_name: mailien-api
    restart: unless-stopped
    read_only: true
    security_opt:
      - no-new-privileges:true
    tmpfs:
      - /tmp:size=32M
    env_file:
      - .env
    # Uncomment if connecting to PostgreSQL running directly on the VPS host (Case B):
    extra_hosts:
      - "host.docker.internal:host-gateway"
    healthcheck:
      test: ["CMD", "/usr/local/bin/mailien-api", "--healthcheck"]
      interval: 30s
      timeout: 5s
      retries: 3
      start_period: 10s
    deploy:
      resources:
        limits:
          cpus: "1.0"
          memory: 256M
    networks:
      - traefik
      # If existing Postgres runs in a Docker container (Case A), also attach its network here:
      # - postgres-net
    labels:
      - "traefik.enable=true"
      - "traefik.docker.network=traefik"
      - "traefik.http.routers.mailien-api.rule=Host(`mailien-api.caballus.tech`)"
      - "traefik.http.routers.mailien-api.entrypoints=websecure"
      - "traefik.http.routers.mailien-api.tls=true"
      - "traefik.http.routers.mailien-api.tls.certresolver=letsencrypt"
      - "traefik.http.routers.mailien-api.middlewares=mailien-headers@docker,mailien-ratelimit@docker"
      - "traefik.http.services.mailien-api.loadbalancer.server.port=8080"
      - "traefik.http.services.mailien-api.loadbalancer.healthcheck.path=/healthz"
      - "traefik.http.services.mailien-api.loadbalancer.healthcheck.interval=15s"
      # Security headers
      - "traefik.http.middlewares.mailien-headers.headers.stsSeconds=31536000"
      - "traefik.http.middlewares.mailien-headers.headers.stsIncludeSubdomains=true"
      - "traefik.http.middlewares.mailien-headers.headers.contentTypeNosniff=true"
      - "traefik.http.middlewares.mailien-headers.headers.frameDeny=true"
      - "traefik.http.middlewares.mailien-headers.headers.referrerPolicy=no-referrer"
      # Edge rate limit (per IP; per-user quotas enforced in API)
      - "traefik.http.middlewares.mailien-ratelimit.ratelimit.average=60"
      - "traefik.http.middlewares.mailien-ratelimit.ratelimit.burst=120"

networks:
  traefik:
    external: true
  # postgres-net:
  #   external: true
```

### 6.3 `.env` Template (`/opt/mailien-cloud/.env`, `chmod 600`)

```dotenv
APP_BASE_URL=https://mailien-api.caballus.tech
WEB_BASE_URL=https://mailien.caballus.tech
PORT=8080
LOG_LEVEL=info

# Existing VPS PostgreSQL (use existing container hostname for Case A, or host.docker.internal for Case B)
DATABASE_URL=postgres://mailien_app:<mailien-db-password>@host.docker.internal:5432/mailien_cloud?sslmode=prefer

# JWT Signing (Ed25519 private key PEM, base64-encoded)
JWT_ED25519_PRIVATE_KEY_B64=<generate-ed25519-key>

# AI Upstream (Paid zero-training tiers)
GEMINI_API_KEY=<google-ai-paid-key>
GEMINI_MODEL=gemini-2.5-flash
OPENROUTER_API_KEY=<openrouter-fallback-key>
OPENROUTER_MODEL=google/gemini-2.5-flash
AI_MONTHLY_QUOTA_PRO=1500

# Existing Stripe Account (Mailien Pro product + dedicated portal & webhook)
STRIPE_SECRET_KEY=sk_live_...
STRIPE_WEBHOOK_SECRET=whsec_...
STRIPE_PRICE_PRO_MONTHLY=price_...
STRIPE_PRICE_PRO_ANNUAL=price_...
STRIPE_PORTAL_CONFIG_ID=bpc_...

# Transactional Email (Magic Link / 6-Digit OTP)
SMTP_HOST=smtp.resend.com
SMTP_PORT=587
SMTP_USER=resend
SMTP_PASS=re_...
SMTP_FROM="Mailien <auth@mailien.caballus.tech>"
```

### 6.4 Backup Strategy & KVM2 Resource Footprint
- **Automated Encrypted Backups:** Daily `systemd` timer at `03:15 UTC` dumping only the `mailien_cloud` database from your existing Postgres server (piggybacking on or running alongside your existing VPS backups):
  ```sh
  # If Postgres is on the host (replace with `docker exec <pg-container> pg_dump ...` if containerized):
  sudo -u postgres pg_dump -Fc mailien_cloud \
    | age -r "$BACKUP_AGE_PUBLIC_KEY" \
    > "/var/backups/mailien/mailien-$(date +%F).dump.age"
  # Sync encrypted dumps off-box via rclone to Cloudflare R2 / Backblaze B2 (keep 30 days)
  rclone copy /var/backups/mailien/ b2:mailien-backups/ --max-age 2d
  find /var/backups/mailien/ -name '*.dump.age' -mtime +14 -delete
  ```
- **Restore Drill:** Monthly automated test restoring the latest dump into a throwaway database/container and running `SELECT count(*) FROM users;`.
- **Incremental Resource Footprint on Hostinger KVM2 (reusing existing Postgres):**

| Component | Idle RAM | Peak RAM (500 users) | Disk (1 year, 500 users) |
| :--- | :---: | :---: | :---: |
| `mailien-web` (`nginx:alpine`) | ~6 MB | ~15 MB | ~15 MB (`site/` + `assets/`) |
| `mailien-api` (Go) | ~25 MB | ~90 MB | ~20 MB image |
| `mailien_cloud` DB (in existing Postgres) | ~0 MB extra | ~40 MB shared buffers | ~150–400 MB (snapshots + WAL) |
| Local encrypted backups (14d) | 0 MB | — | < 200 MB |
| **Total Incremental Footprint** | **~31 MB** | **~145 MB** | **< 700 MB** |

Reusing your existing PostgreSQL server eliminates a duplicate database engine (~75–250 MB RAM saved), leaving almost the entire KVM2 VPS free for your existing Caballus workloads.

---

## 7. Security, Privacy, E2EE Sync & Unit Economics

### 7.1 Client-Side E2EE Sync Design
The server is an untrusted blob store for sync data:
1. **Master Sync Key (MSK):** On first setup, Machine A generates a 128-bit random **Sync Recovery Key** (displayed as 6 readable groups, e.g. `ABCD-EFGH-...`, or derived from a user passphrase) and stores the derived 256-bit MSK in OS `libsecret` (`SecretStore`).
2. **Key Derivation:**
   - Passphrase/Recovery Key + 16-byte random salt (salt stored in `sync_snapshots` or derived from `user_id` domain separation) → **Argon2id** (`m=64 MiB, t=3, p=1`) → `MSK`.
   - `enc_key = HKDF-SHA256(MSK, info="mailien-sync-enc-v1")`.
3. **Authenticated Encryption:**
   - Serialize `DbStore::exportSyncableState(sinceMs)` → gzip compress → encrypt with **XChaCha20-Poly1305** (random 24-byte nonce per upload).
   - **AAD (Associated Data):** `user_id || schema_version || key_version || kind` — prevents ciphertext swapping across users or downgrade attacks.
4. **Multi-Machine Setup:** User signs into Machine B, enters the Sync Recovery Key once → Machine B decrypts `snapshot` + `deltas` and calls `DbStore::mergeSyncableState()`.
5. **Key Rotation & Lost Key:** Rotating the key bumps `key_version` and uploads a fresh compacted snapshot. If a user loses their Recovery Key on all machines, **Settings → Reset Cloud Sync Vault** deletes server ciphertext (`DELETE /v1/sync`) and re-uploads from the local SQLite database.

### 7.2 AI Proxy Privacy & Hardening
- **No Content Logging:** Request middleware explicitly excludes `/v1/ai/scam-check` request/response bodies from structured access logs and panic dumps. Only `{user_id, latency_ms, status_code, model, input_tokens, output_tokens, cached}` are logged.
- **Zero-Training Upstreams:**
  - Primary: **Google Gemini Paid API** (`gemini-2.5-flash` with `thinkingConfig: { thinkingBudget: 0 }` for deterministic low-latency JSON classification; Google's paid API terms prohibit training on prompts/responses).
  - Fallback: **OpenRouter** with `provider: { data_collection: "deny" }`.
- **Client-Side Escalation Efficiency:** Mailien desktop only escalates emails scoring `>= 25` on local heuristics (typically 2–5% of inbox mail) and skips messages already carrying the `"Scam Check"` label from another machine.

### 7.3 Unit Economics ($6/mo vs. $8/mo)

**Per-Check AI Token Math** (directly derived from `src/scam_shield.cpp`):
- System prompt (~115 tokens) + metadata + `body_text` (capped at 3,500 chars; average ~1,800 chars) ≈ **550 input tokens** average (~1,150 max).
- Structured JSON verdict (`verdict`, `confidence`, `red_flags`, `summary`) ≈ **120 output tokens**.
- **Gemini 2.5 Flash (non-thinking, paid API):** ~$0.30 / 1M input, ~$2.50 / 1M output (or ~$0.15/$0.60 via `gemini-2.0-flash` / `gpt-4o-mini` fallback):
  - **Cost per AI check:** `(550 × $0.30 + 120 × $2.50) / 1,000,000` ≈ **$0.00047** (~0.05¢/check; ~$0.00016 on `gpt-4o-mini`).
- **Typical User (1,500 emails/mo → 4% flagged = 60 checks/mo):** **~$0.03 / user / month**.
- **Heavy User hitting full quota (1,500 checks/mo):** **~$0.70 / user / month** worst case.

**Monthly Per-Subscriber P&L:**

| Line Item | Pro $6/mo (Monthly) | Pro $58/yr ($4.83/mo) | Pro $8/mo (Monthly) |
| :--- | :---: | :---: | :---: |
| Gross Revenue / mo | $6.00 | $4.83 | $8.00 |
| Stripe Card Fee (2.9% + $0.30) | -$0.47 | -$0.17 | -$0.53 |
| Stripe Tax (~0.5%) | -$0.03 | -$0.02 | -$0.04 |
| AI Inference (typical 60 checks) | -$0.03 | -$0.03 | -$0.03 |
| Amortized VPS + Backup + SMTP (@ 200 users) | -$0.08 | -$0.08 | -$0.08 |
| **Net Margin (typical user)** | **$5.39 (89.8%)** | **$4.53 (93.8%)** | **$7.32 (91.5%)** |
| **Net Margin (max-quota 1,500 checks)** | **$4.72 (78.7%)** | **$3.86 (79.9%)** | **$6.65 (83.1%)** |

**Breakeven:** Hostinger KVM2 + domain + B2 backups + Resend free/starter tier costs ~$15–$25/mo total — **5 paying subscribers** cover 100% of fixed infrastructure costs.

---

## 8. Tier 2 Roadmap (Always-On Cloud & Credentialed Services)

Tier 2 introduces server-held email tokens and always-on background workers. Keep it cleanly isolated from Tier 1 (separate opt-in consent, separate service container, and higher Pro+ tier at **$10–$12/mo**) so Tier 1 stays zero-credential and ships fast.

### 8.1 24/7 Background Scam Guardian (Mobile Protection When Desktop Is Closed)
- **Problem Solved:** Today, Mailien desktop applies the `"Scam Check"` server label so users see warnings on iOS/Android Mail — but only while a Linux machine is awake.
- **Design:** Opt-in cloud worker (`mailien-guardian`) maintains Fastmail JMAP `EventSource` / WebPush subscriptions and Gmail `users.watch` (Cloud Pub/Sub) notifications. On new inbound mail, it fetches headers + truncated plain text in memory, runs the same heuristic + AI pipeline, applies `"Scam Check"` via JMAP/Gmail API, and discards the message body immediately.
- **Security Prerequisite:** Envelope-encrypted credential vault (per-user DEK wrapped by a KMS/age master key stored outside Postgres, strict least-privilege scopes, instant one-click token revocation).

### 8.2 Cloud Scheduled Send & Snooze
- **Design:** Desktop writes scheduled-send payloads (or draft IDs) and snooze timers (`thread_remote_id`, `wake_at`) to `POST /v1/jobs/schedule`. A lightweight Postgres-backed worker triggers JMAP `EmailSubmission/set`, Gmail `drafts.send`, or re-applies `INBOX` label at `wake_at` even when the user's laptop is closed.

### 8.3 One-Click Gmail OAuth (Google CASA Tier 2 Audit)
- **Current MIT Desktop UX:** Users import their own Google Cloud `client_secret.json` (zero Google review friction, full privacy).
- **Tier 2 Cloud UX:** One-click *"Sign in with Google"* using Mailien's verified Google Cloud OAuth client.
- **Compliance Requirements:**
  - `gmail.modify` is a Google **Restricted Scope**, requiring Google API Services User Data Policy (Limited Use) compliance, published privacy policy/ToS on `mailien.caballus.tech`, domain verification, demo video, and an **annual CASA Tier 2 security assessment** (~$500–$1,800/yr via an authorized assessor, covering OWASP ASVS Level 2).
- **Trigger to Execute:** Defer until Mailien Pro reaches ~150+ paying subscribers (~$10k ARR) so CASA audit costs remain <15% of annual revenue.

### 8.4 Remote Hosted MCP (Mobile & Cloud AI Agents)
- **Design:** Expose Mailien's existing 28-tool MCP surface (search, read, label, draft, calendar, contacts, scam check) over **Streamable HTTP** at `https://mailien-api.caballus.tech/mcp` secured with **OAuth 2.1 + PKCE** (MCP Remote Auth spec) so users can connect Claude mobile, ChatGPT, or remote Antigravity agents when their Linux desktop is offline.
- **Safety Controls:** Enforce the user's synced `mcp_allow_send` and `mcp_allow_permanent_delete` flags server-side (default `false`), plus per-token scope restrictions (read-only vs. draft vs. send) and an audit log of tool invocations (tool name + timestamp only, no email contents).

---

## 9. Recommended Rollout Sequence

1. **Phase 1 (Weeks 1–2):** Provision the isolated `mailien_cloud` DB + `mailien_app` role on your existing VPS Postgres; deploy `mailien-web` (reusing `site/` + `assets/` on `mailien.caballus.tech`) and `mailien-api` (`mailien-api.caballus.tech`) behind Traefik; add the `Mailien Pro` product, scoped Billing Portal (`bpc_...`), and app-filtered webhook to your existing Stripe account; ship `/v1/auth/*`, `/v1/billing/*`, `/v1/webhooks/stripe`, and `/v1/ai/scam-check`.
2. **Phase 2 (Weeks 3–4):** Implement `/v1/sync` (E2EE snapshot + delta endpoints) and wire `DbStore::exportSyncableState()` / `mergeSyncableState()` + `ScamShield` `"mailien_cloud"` provider in the desktop app.
3. **Phase 3 (Week 5):** Beta test with Stripe Test Mode → live switch, run backup/restore drill, add pricing/privacy/terms pages on `mailien.caballus.tech` and canonical-redirect the GitHub Pages root while keeping the pacman repo URL intact.
4. **Phase 4 (Post-PMF / >150 subs):** Execute CASA Tier 2 audit and launch Tier 2 Pro+ (24/7 Background Scam Guardian, Scheduled Send/Snooze, Remote Hosted MCP).
