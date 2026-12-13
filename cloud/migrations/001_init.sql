-- Mailien Cloud Tier 1 Schema (PostgreSQL 14+, idempotent on startup)
-- Extensions citext and pgcrypto are created in 000_provision_vps.sql
-- (both are trusted extensions in PG 13+, so IF NOT EXISTS also succeeds for DB owner).

CREATE EXTENSION IF NOT EXISTS citext;
CREATE EXTENSION IF NOT EXISTS pgcrypto;

-- 1. Accounts
CREATE TABLE IF NOT EXISTS users (
    id                 UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    email              CITEXT NOT NULL UNIQUE,
    stripe_customer_id TEXT UNIQUE,
    created_at         TIMESTAMPTZ NOT NULL DEFAULT now(),
    deleted_at         TIMESTAMPTZ
);

-- 2. Passwordless Magic-Link / 6-Digit OTP Challenges (short-lived, purged hourly)
CREATE TABLE IF NOT EXISTS auth_challenges (
    id            UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    email         CITEXT NOT NULL,
    code_hash     BYTEA NOT NULL,          -- SHA-256 of 6-digit OTP
    token_hash    BYTEA NOT NULL UNIQUE,   -- SHA-256 of magic-link token
    attempts      SMALLINT NOT NULL DEFAULT 0,
    expires_at    TIMESTAMPTZ NOT NULL,
    consumed_at   TIMESTAMPTZ,
    created_at    TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS idx_auth_challenges_email ON auth_challenges (email, created_at DESC);

-- 3. Rotating Device Refresh Tokens
CREATE TABLE IF NOT EXISTS refresh_tokens (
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
CREATE INDEX IF NOT EXISTS idx_refresh_user_active ON refresh_tokens (user_id) WHERE revoked_at IS NULL;

-- 4. Stripe Subscriptions & Entitlements
CREATE TABLE IF NOT EXISTS subscriptions (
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
CREATE TABLE IF NOT EXISTS stripe_events (
    event_id     TEXT PRIMARY KEY,
    event_type   TEXT NOT NULL,
    processed_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- 6. E2EE Sync — Latest Compacted Snapshot (1 row per user)
CREATE TABLE IF NOT EXISTS sync_snapshots (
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
CREATE TABLE IF NOT EXISTS sync_deltas (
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
CREATE INDEX IF NOT EXISTS idx_sync_deltas_user_seq ON sync_deltas (user_id, seq ASC);

-- 8. Monthly AI Usage Metering (Aggregated Counters Only — Zero Message Content)
CREATE TABLE IF NOT EXISTS ai_usage_monthly (
    user_id                 UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    period_ym               CHAR(7) NOT NULL,                  -- e.g. '2026-12'
    requests_count          INTEGER NOT NULL DEFAULT 0,
    input_tokens            BIGINT NOT NULL DEFAULT 0,
    output_tokens           BIGINT NOT NULL DEFAULT 0,
    estimated_cost_microusd BIGINT NOT NULL DEFAULT 0,
    updated_at              TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (user_id, period_ym)
);

-- 9. Short-TTL Multi-Machine AI Verdict Dedupe Cache (24h TTL, Verdict JSON Only — Zero Email Text)
CREATE TABLE IF NOT EXISTS ai_verdict_cache (
    user_id             UUID NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    message_fingerprint TEXT NOT NULL,
    verdict_json        JSONB NOT NULL,                       -- only {verdict, confidence, red_flags, summary, model}
    expires_at          TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (user_id, message_fingerprint)
);
CREATE INDEX IF NOT EXISTS idx_ai_verdict_cache_exp ON ai_verdict_cache (expires_at);
