# Self-Hosting Mailien Cloud (`mailien-api`)

Run your own private Mailien Cloud backend with Docker Compose for **E2EE cross-device sync** and optional **Managed AI Scam Shield** — no Stripe account, no SaaS dependency, and zero email credentials on the server.

Prebuilt multi-arch images (`linux/amd64`, `linux/arm64`) are published to `ghcr.io/rheckart/mailien-cloud-api:latest`.

## 1. 3-Minute Docker Compose Quickstart

```sh
git clone https://github.com/rheckart/mailien.git
cd mailien/cloud
cp .env.selfhost.example .env
chmod 600 .env
```

Edit `.env` and set the two required values:

- `POSTGRES_PASSWORD`: use a long random alphanumeric/hex secret (for example, `openssl rand -hex 24`).
- `ALLOWED_EMAILS`: comma-separated list of email addresses permitted to sign in (for example, `you@example.com`).

Start Postgres and `mailien-api`:

```sh
docker compose -f docker-compose.selfhost.yml up -d
```

Verify the server is healthy:

```sh
docker compose -f docker-compose.selfhost.yml ps
curl http://127.0.0.1:8080/healthz
# {"ok":true,"self_hosted":true}
```

On first startup, `mailien-api` automatically:
1. Applies database migrations (`mailien_cloud`).
2. Generates and persists an Ed25519 JWT signing key at `/data/jwt_ed25519.pem` inside the `mailien_data` volume (unless `JWT_ED25519_PRIVATE_KEY_B64` is explicitly set).
3. Enables self-hosted entitlement (`self_hosted` / `active`) for users matching `ALLOWED_EMAILS` with all Stripe billing endpoints disabled.

> [!NOTE]
> To allow open registration on a private network without maintaining `ALLOWED_EMAILS`, set `ALLOW_OPEN_REGISTRATION=true` in `.env` (keep at least your own address in `ALLOWED_EMAILS` or remove the `:?` check on `ALLOWED_EMAILS` in `docker-compose.selfhost.yml`).

## 2. Getting Your 6-Digit Login Code (OTP)

By default, when `SMTP_HOST` is empty, `SMTP_MODE` defaults to `log` and prints the 6-digit login code to container logs instead of sending an email.

Watch the logs while signing in from Mailien Desktop:

```sh
docker compose -f docker-compose.selfhost.yml logs -f mailien-api
```

Look for the `"self-hosted auth login code"` JSON log entry containing `"email"`, `"code"`, and `"challenge_id"`. Codes expire after 10 minutes.

## 3. Connecting Mailien Desktop & E2EE Sync

1. Open Mailien Desktop and go to **Settings → Mailien Pro**.
2. Expand **Self-Hosted Server** and enter your server URL (for example `http://127.0.0.1:8080` on the same machine, or your HTTPS URL for multi-device sync), then click **Save Server URL**.
   - You can also override the server URL via the `MAILIEN_CLOUD_API_URL` environment variable.
   - Switching servers signs out of the previous Cloud session cleanly without touching your local Fastmail/Gmail accounts, BYOK keys, or local MCP server.
3. Enter an email address from `ALLOWED_EMAILS` and click **Send Login Code**.
4. Paste the 6-digit code from `docker logs` (or email if SMTP is configured) and click **Verify & Sign In**.
5. Under **Encrypted Cross-Device Sync**, click **Initialize Encrypted Vault** (optionally set a custom passphrase, or leave blank to auto-generate a Recovery Key).
6. **Save your Sync Recovery Key** in a password manager. Payloads are encrypted client-side with Argon2id + HKDF-SHA256 + XChaCha20-Poly1305 — the server stores only ciphertext and cannot recover a lost key.
7. On your other devices, configure the same server URL, sign in with the same email, and enter your Sync Recovery Key to unlock and sync.

## 4. HTTPS Options for Multi-Device Sync

`docker-compose.selfhost.yml` binds to `127.0.0.1:8080` by default so your API is never exposed unencrypted on a public interface. Choose one of these options to reach it from multiple machines over HTTPS:

### Option A: Tailscale Serve (Private Tailnet, Zero Open Ports)

```sh
tailscale serve --bg 8080
```

Set `APP_BASE_URL` and `WEB_BASE_URL` in `.env` to your `https://<node>.<tailnet>.ts.net` URL, restart `mailien-api`, and enter that URL in Mailien Desktop on every Tailnet device.

### Option B: Caddy (2-Line Automatic Let's Encrypt)

Point DNS for `mail.example.com` to your server and add to `/etc/caddy/Caddyfile`:

```caddyfile
mail.example.com {
    reverse_proxy 127.0.0.1:8080
}
```

Reload Caddy (`sudo systemctl reload caddy`), set `APP_BASE_URL=https://mail.example.com` and `WEB_BASE_URL=https://mail.example.com` in `.env`, and run `docker compose -f docker-compose.selfhost.yml up -d`.

### Option C: Traefik

Add a `docker-compose.override.yml` attaching `mailien-api` to your external Traefik network with router labels (`Host(\`mail.example.com\`)`, `entrypoints=websecure`, `tls.certresolver=letsencrypt`, `loadbalancer.server.port=8080`) and set `APP_BASE_URL=https://mail.example.com` in `.env`.

## 5. Optional AI Proxy vs. Sync-Only Mode

### Sync-Only Mode (Default)

Leave all `GEMINI_*` and `OPENROUTER_*` variables unset. `/v1/ai/scam-check` returns `503 ai_not_configured`, and Mailien Desktop continues using local Scam Shield heuristics plus your local **BYOK** AI configuration (Gemini, OpenAI, OpenRouter, Anthropic, or local Ollama) with no server AI keys needed.

### Server-Side AI Proxy Options

Configure one or more upstreams in `.env` and run `docker compose -f docker-compose.selfhost.yml up -d`:

- **Google Gemini**:
  ```dotenv
  GEMINI_API_KEY=AIza...
  GEMINI_MODEL=gemini-2.5-flash
  ```
- **OpenRouter**:
  ```dotenv
  OPENROUTER_API_KEY=sk-or-...
  OPENROUTER_MODEL=google/gemini-2.5-flash
  ```
- **Ollama / OpenAI-Compatible Endpoint** (`docker-compose.selfhost.yml` maps `host.docker.internal` to the host gateway on Linux):
  ```dotenv
  OPENROUTER_BASE_URL=http://host.docker.internal:11434/v1
  OPENROUTER_MODEL=llama3.2
  # OPENROUTER_API_KEY=   # leave empty for local Ollama; set if your proxy requires a Bearer token
  ```

`AI_MONTHLY_QUOTA_PRO` defaults to `100000` in self-hosted mode.

## 6. Optional SMTP Setup

To send 6-digit login codes via email instead of reading `docker logs`, set your SMTP details in `.env`:

```dotenv
SMTP_MODE=smtp
SMTP_HOST=smtp.example.com
SMTP_PORT=587
SMTP_USER=your-user
SMTP_PASS=your-password
SMTP_FROM=Mailien <auth@example.com>
```

When `SMTP_HOST` is non-empty, `SMTP_MODE` automatically defaults to `smtp`. Leave `SMTP_USER` and `SMTP_PASS` empty if using an unauthenticated local SMTP relay.

## 7. Updating & Backing Up

### Updating

```sh
cd mailien/cloud
docker compose -f docker-compose.selfhost.yml pull
docker compose -f docker-compose.selfhost.yml up -d
```

### Backing Up

Your database (`mailien_pgdata`) holds users, active refresh tokens, and encrypted sync blobs. The `mailien_data` volume holds the auto-generated `/data/jwt_ed25519.pem` signing key.

Back up PostgreSQL:

```sh
docker compose -f docker-compose.selfhost.yml exec -T postgres \
  pg_dump -U mailien -Fc mailien_cloud > "mailien-$(date -u +%F).dump"
```

Optionally back up the auto-generated JWT key (if lost, `mailien-api` creates a new one and devices just sign in again with a 6-digit OTP; encrypted sync data stays intact in Postgres):

```sh
docker compose -f docker-compose.selfhost.yml cp mailien-api:/data/jwt_ed25519.pem ./jwt_ed25519.pem
chmod 600 ./jwt_ed25519.pem
```

Restore a PostgreSQL dump:

```sh
docker compose -f docker-compose.selfhost.yml exec -T postgres \
  pg_restore -U mailien -d mailien_cloud --clean --if-exists < mailien-YYYY-MM-DD.dump
```
