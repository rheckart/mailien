# Mailien Cloud API (`mailien-api`)

Tier 1 MVP backend for **Mailien Pro** (`https://mailien-api.caballus.tech`) and self-hosted Mailien Cloud servers, built in Go 1.24+ for deployment via Docker Compose alongside PostgreSQL.

## Architecture & Guarantees

- **Zero email credentials on server**: Mailien desktop talks directly to Fastmail and Gmail.
- **Privacy-safe AI proxy (`POST /v1/ai/scam-check`)**: Validates Pro entitlement, deduplicates 24h verdicts by client hash (`ai_verdict_cache`), enforces monthly quota (`1,500/mo`), calls Gemini 2.5 Flash (`thinkingBudget: 0`) with OpenRouter (`data_collection: "deny"`) fallback, and **never** logs or persists email bodies or context.
- **E2EE state sync (`GET/POST/DELETE /v1/sync`)**: Stores opaque XChaCha20-Poly1305 snapshots and deltas with strictly monotonic per-user `BIGSERIAL` sequence allocation (`FOR UPDATE` + `nextval`), `409 Conflict` delta recovery, and automatic compaction hints (`>50` deltas).
- **Shared Stripe account isolation**: Checkout/Portal sessions tag `metadata.app = "mailien"`, Billing Portal uses a scoped `STRIPE_PORTAL_CONFIG_ID` (`bpc_...`), and `/v1/webhooks/stripe` drops non-Mailien events (`{"received":true,"ignored":true}`) before touching Postgres.

## Self-Hosting (Docker)

You can self-host `mailien-api` for free with Docker Compose (`SELF_HOSTED=true`) for E2EE cross-device sync and optional AI scam checks — with no Stripe keys required, automatic `/data/jwt_ed25519.pem` key generation, `ALLOWED_EMAILS` access control, and log-based 6-digit OTP codes by default.

```sh
cp .env.selfhost.example .env
chmod 600 .env
# Edit POSTGRES_PASSWORD and ALLOWED_EMAILS in .env
docker compose -f docker-compose.selfhost.yml up -d
```

See [docs/self-hosting.md](../docs/self-hosting.md) and [`docker-compose.selfhost.yml`](docker-compose.selfhost.yml) for HTTPS reverse-proxy setup (Tailscale Serve, Caddy, Traefik), optional Gemini/OpenRouter/Ollama config, SMTP, and backups.

## Initial VPS Provisioning (Hosted SaaS)

### 1. Provision isolated PostgreSQL database & role

Run [`migrations/000_provision_vps.sql`](migrations/000_provision_vps.sql) once as the PostgreSQL superuser (replace `<generate-32-byte-hex>` first):

```sh
openssl rand -hex 32
psql -U postgres -f migrations/000_provision_vps.sql
```

`mailien-api` automatically runs idempotent schema migrations (`migrations/001_init.sql`) on startup.

### 2. Generate Ed25519 JWT signing key

```sh
openssl genpkey -algorithm Ed25519 | base64 -w0
```

Put the output in `JWT_ED25519_PRIVATE_KEY_B64`.

### 3. Configure Stripe (shared account safe)

1. Create product **Mailien Pro** (tax code `txcd_10103001`, metadata `app=mailien`) with monthly (`$6.00/mo`) and annual (`$58.00/yr`) prices.
2. Create the scoped Customer Portal configuration:
   ```sh
   STRIPE_SECRET_KEY=sk_live_... \
   STRIPE_PRODUCT_ID=prod_... \
   STRIPE_PRICE_PRO_MONTHLY=price_... \
   STRIPE_PRICE_PRO_ANNUAL=price_... \
   ./scripts/provision-stripe-portal.sh
   ```
3. Create a Stripe webhook endpoint pointing to `https://mailien-api.caballus.tech/v1/webhooks/stripe` subscribed to:
   - `checkout.session.completed`
   - `customer.subscription.created`
   - `customer.subscription.updated`
   - `customer.subscription.deleted`
   - `invoice.paid`
   - `invoice.payment_failed`

### 4. Deploy with Docker Compose + Traefik

```sh
mkdir -p /opt/mailien-cloud/web /opt/mailien-cloud/scripts
cp docker-compose.yml /opt/mailien-cloud/
cp .env.example /opt/mailien-cloud/.env
chmod 600 /opt/mailien-cloud/.env
# Fill in /opt/mailien-cloud/.env, sync site/ + assets/ into /opt/mailien-cloud/web/
cd /opt/mailien-cloud && docker compose up -d
```

### 5. Automated Encrypted Backups (`03:15 UTC`)

```sh
cp scripts/backup.sh scripts/restore-drill.sh /opt/mailien-cloud/scripts/
chmod 700 /opt/mailien-cloud/scripts/*.sh
cp scripts/mailien-backup.service scripts/mailien-backup.timer /etc/systemd/system/
# Create /opt/mailien-cloud/.backup.env (chmod 600) with BACKUP_AGE_PUBLIC_KEY and optional POSTGRES_CONTAINER / RCLONE_DEST
systemctl daemon-reload
systemctl enable --now mailien-backup.timer
```

Run a monthly restore verification drill:

```sh
BACKUP_AGE_IDENTITY=/root/mailien-backup.key DRILL_USE_DOCKER=1 ./scripts/restore-drill.sh
```

## Local Build & Testing (via Docker)

```sh
# Unit tests (MemoryStore, rate limiting, Stripe signature & app filter, AI fallback, sync validation)
docker run --rm -v "$PWD/..:/src" -v mailien-gomodcache:/go/pkg/mod -w /src/cloud golang:1.24-alpine \
  sh -c "apk add --no-cache gcc musl-dev && CGO_ENABLED=1 go test -race -v ./..."

# Container image build
docker build -t mailien-cloud-api:test .
```

To run the full PostgreSQL 16 integration suite, set `TEST_DATABASE_URL` to a running Postgres 16 database and run `go test -race -v ./internal/store/... ./internal/httpapi/...`.
