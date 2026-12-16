<img src="assets/icon.png" width="96" height="96" alt="Mailien">

# Mailien

A native, keyboard-first email, calendar, and contacts client for Omarchy Linux (C++ / Qt 6 Quick / Qt WebEngine), built with an Omamail-inspired flat UI and direct server-verified sync for Fastmail and Gmail.

**Website:** [mailien.caballus.tech](https://mailien.caballus.tech/) · **Self-Hosting Walkthrough:** [mailien.caballus.tech/self-host](https://mailien.caballus.tech/self-host/) ([docs/self-hosting.md](docs/self-hosting.md)) · **Arch Pacman Repo (GitHub Pages):** [rheckart.github.io/mailien](https://rheckart.github.io/mailien/)

## What's New in v0.7.0

- **Optional Mailien Pro (Zero-Credential Cloud):** Passwordless 6-digit email OTP sign-in and Stripe checkout/portal inside **Settings → Mailien Pro** unlock Managed AI Scam Shield (1,500 checks/mo via Gemini 2.5 Flash + OpenRouter zero-data-retention fallback with 24h cross-device verdict deduplication) and client-side E2EE Cross-Device State Sync (`Argon2id` + `HKDF-SHA256` + `XChaCha20-Poly1305`) for trusted senders, remote-image allowlists, scam verdicts, and 14 safe preferences — without ever uploading email bodies or Fastmail/Gmail credentials.
- **Self-Hosted Mailien Pro (Docker):** Run your own private `mailien-api` + PostgreSQL 16 backend (`SELF_HOSTED=true`, `ALLOWED_EMAILS`, zero Stripe config, container-log OTP codes, auto-generated persistent Ed25519 JWT keys, multi-arch `linux/amd64` + `linux/arm64` GHCR image, optional Gemini / OpenRouter / Ollama AI) and connect Mailien Desktop via **Settings → Mailien Pro → Self-Hosted Server** (or `MAILIEN_CLOUD_API_URL`). See [docs/self-hosting.md](docs/self-hosting.md) and [mailien.caballus.tech/self-host](https://mailien.caballus.tech/self-host/).
- **All `v0.6.x` Desktop Upgrades Included:** Fast wheel/touchpad scrolling with always-visible scrollbars, overflow fades, and position bars (including the new Mailien Pro tab), automatic midnight calendar date rollover, multi-select bulk actions, sidebar **Mark all as read**, and one-click OTP **Copy code** / **Copy & delete** actions.
- **100% MIT Open-Source Core Stays Free:** Direct Fastmail/Gmail sync, local Scam Shield heuristics, BYOK AI, and the 28-tool MCP server require no account or subscription (Arch packaging now links `libsodium` and `zlib` for client-side E2EE sync).

## Install (Arch & Omarchy Linux)

### Pacman Repository (Recommended — automatic updates via `pacman -Syu`)

Add the `[mailien]` repository to `/etc/pacman.conf` once:

```sh
sudo tee -a /etc/pacman.conf <<'EOF'

[mailien]
SigLevel = Optional TrustAll
Server = https://rheckart.github.io/mailien/$arch
EOF
```

Then sync and install:

```sh
sudo pacman -Sy mailien
```

Future releases install automatically when you run `sudo pacman -Syu`. To uninstall, run `sudo pacman -R mailien`.

### Direct GitHub Release (`pacman -U`)

Install the latest prebuilt `x86_64` package directly without adding a repository:

```sh
PKG_URL="$(curl -fsSL https://api.github.com/repos/rheckart/mailien/releases/latest \
  | grep -oE 'https://[^"]+\.pkg\.tar\.zst' | head -n1)"
curl -fLO "$PKG_URL" && sudo pacman -U "./$(basename "$PKG_URL")"
```

> **Note:** If you previously installed Mailien locally into `~/.local`, remove it with `xargs rm < build/install_manifest.txt` once the package is installed so `~/.local/share/applications/mailien.desktop` doesn't shadow `/usr/share/applications/mailien.desktop`.

## Screenshots

### Mail & Inline `.ics` Invites
![Mail Inbox and Calendar Invite](assets/screenshots/mail-inbox.png)

### Calendar (Month View)
![Calendar Month View](assets/screenshots/calendar-month.png)

### Unified Contacts
![Contacts View](assets/screenshots/contacts.png)

### Calendar Agenda (Light Theme Support)
![Calendar Agenda Light Theme](assets/screenshots/calendar-agenda-light.png)

## Capabilities

### Mail
- **Fastmail via JMAP:** Uses a Fastmail JMAP API Token (`Bearer`), loads all system mailboxes and custom labels (`mailboxIds`), supports nested labels and aliases (`Identity/get`), real-time SSE `EventSource` push, and Labels-mode Archive (preserves custom labels; files unlabelled mail in Archive) and atomic Trash/Purge.
- **Gmail (two ways):**
  - **Own Google Cloud Desktop OAuth client:** Import `client_secret.json`, sign in locally over loopback PKCE (Gmail, Calendar, and People API scopes), and sync labels, Send-As aliases, history deltas, and threads without Google app-block screens.
  - **App Password (IMAP + SMTP):** Zero Cloud setup via TLS IMAP (`X-GM-LABELS`, `X-GM-THRID`, `X-GM-MSGID`, `IDLE`) and SMTP, with proper Gmail IMAP archive (`INBOX` `\Deleted` + `UID EXPUNGE`).
- **Explicit server verification:** Pending operations persist in SQLite (`outbox_ops`). Network errors queue and retry; server rejections roll back local state and surface an error banner.
- **Multi-select & bulk actions:** Select multiple conversations (`Ctrl+Click`, `Shift+Click`, `Ctrl+A`, `Shift+J`/`K`) to bulk Archive, Trash/Restore/Delete Forever, Mark Read/Unread, Star/Unstar, toggle tristate Labels, or mark Spam; right-click any sidebar label or mailbox to **Mark all as read** across Fastmail JMAP, Gmail OAuth API, and Gmail IMAP.
- **One-time verification codes (OTP):** Automatically extracts 2FA/verification codes from incoming emails and surfaces one-click **Copy code** and **Copy & delete email** (or **Copy & delete forever** in Trash) in OS desktop notifications and a sticky reader banner.
- **Fast scrolling & position indicators:** Snappy wheel and touchpad scrolling across every list, email body, calendar, and dialog, paired with always-visible themed scrollbars, top/bottom overflow fades, a reader progress hairline, and compact position bars with live item range, `Top` / `%` / `Bottom` status, click-to-scrub mini-track, and one-click `↑`/`↓` jumps.
- **Privacy & security:** Credentials stored in the OS Secret Service (`libsecret`), HTML sanitized, JavaScript disabled in the reader, and remote images blocked by default with one-click per-thread loading or persistent **Always allow sender** rules.

### Calendar, Contacts & Desktop Integration
- **Calendar (Day / Week / Month / Agenda):** Synchronizes Fastmail CalDAV (`https://caldav.fastmail.com` with canonical JMAP username discovery) and Google Calendar REST v3, expands recurring `RRULE` events, creates/edits/deletes events, surfaces inline `.ics` email invite cards with RSVP (**Accept / Maybe / Decline / Add / Open Calendar**), and offers a persisted **Deduplicate events** toggle across calendars.
- **Unified Contacts:** Synchronizes Fastmail CardDAV (`https://carddav.fastmail.com`) and Google People API v1 address books, supports searching, creating, editing, and deleting contacts, and powers recipient autocomplete in Compose.
- **System Tray & Reminders:** D-Bus `StatusNotifierItem` (`com.canonical.dbusmenu`) tray icon with unread count, `--background` launch mode, close-to-tray option, and desktop notifications for upcoming event reminders.
- **Live Omarchy integration:** Follows `~/.local/state/omarchy/current/theme/colors.toml`, `shell.toml` font settings, Hyprland window rounding, Omarchy language selection, desktop notifications, and `mailto:` links.

### Scam Shield (Local Heuristics + Optional AI)
- **Zero-cost local phishing analysis:** Checks known-contact mismatches, display-name lookalikes, SPF/DKIM/DMARC authentication results, and suspicious link hosts locally, with automatic `"Scam Check"` server labeling (for mobile visibility), desktop notifications, and one-click **Looks Safe (Trust)** and **Scam** actions.
- **BYOK AI triage (free forever):** Escalate flagged messages to your own API key (Google Gemini, OpenAI, OpenRouter, Anthropic) or a local Ollama server — or use **Mailien Pro** (hosted or self-hosted).

### Built-in MCP Server (Antigravity & LLM Integration)
Mailien ships with a full-service Model Context Protocol (MCP) server (28 tools, plus resources and prompts) for reading, searching, organizing, deleting, drafting, replying, forwarding, syncing mail, inspecting phishing risk (`check_email_scam`, `list_scam_alerts`), and managing calendars and contacts across all configured Fastmail and Gmail accounts.

- **Stdio transport (Recommended):** Add Mailien to Antigravity, Claude Desktop, Claude Code, Cursor, or T3 Code:
  ```json
  {
    "mcpServers": {
      "mailien": {
        "command": "mailien",
        "args": ["--mcp"]
      }
    }
  }
  ```
  When the Mailien desktop app is open, `mailien --mcp` automatically bridges over a user-only local UNIX socket so changes update the UI live and share existing provider connections. When Mailien is closed, it runs seamlessly in headless mode.
- **Optional Localhost HTTP transport (Streamable HTTP):** Enable in **Settings → MCP** (`http://127.0.0.1:41937/mcp`, protected by a Bearer token stored in Secret Service) and copy the ready-to-paste client JSON config, or adjust safety toggles (**Allow sending emails**, **Allow permanent deletion**).
- **Try with demo data:** `mailien --mcp --demo`

## Mailien Pro & Self-Hosting (Docker)

Mailien Desktop stays **100% MIT open-source and free forever** — local Fastmail/Gmail sync, Scam Shield heuristics, BYOK AI, and the 28-tool local MCP server never require an account or subscription.

- **Optional Hosted Mailien Pro (`$6/mo` or `$58/yr`):** Sign in inside **Settings → Mailien Pro** with a passwordless 6-digit email code for zero-setup Managed AI Scam Shield (1,500 checks/mo) and zero-knowledge E2EE Cross-Device State Sync (Argon2id + HKDF-SHA256 + XChaCha20-Poly1305). Email bodies and Fastmail/Gmail tokens never leave your devices.
- **Self-Host Free via Docker:** Run your own private `mailien-api` + PostgreSQL 16 backend (`SELF_HOSTED=true`, zero Stripe configuration) locked down via `ALLOWED_EMAILS`, with OTP codes logged cleanly to container logs (`docker logs`), optional outbound SMTP, auto-generated persistent Ed25519 JWT keys, E2EE sync, and optional Gemini / OpenRouter / Ollama AI:
  ```sh
  cd cloud
  cp .env.selfhost.example .env   # set POSTGRES_PASSWORD and ALLOWED_EMAILS
  docker compose -f docker-compose.selfhost.yml up -d
  ```
  Then point Mailien Desktop at your instance under **Settings → Mailien Pro → Self-Hosted Server** (or set `MAILIEN_CLOUD_API_URL`). See the step-by-step walkthrough at [mailien.caballus.tech/self-host](https://mailien.caballus.tech/self-host/), [docs/self-hosting.md](docs/self-hosting.md), and [cloud/docker-compose.selfhost.yml](cloud/docker-compose.selfhost.yml).

## Keyboard Shortcuts

| Key | Action |
| --- | --- |
| `Ctrl+1` / `Ctrl+2` / `Ctrl+3` | Switch between Mail, Calendar, and Contacts |
| `j` / `k` | Next / previous conversation |
| `PgUp` / `PgDn` / `Home` / `End` | Scroll active email by page or jump to top / bottom |
| `Ctrl+A` | Select all conversations |
| `Shift+J` / `Shift+K` | Extend selection |
| `e` | Archive conversation (keeps custom labels) |
| `#` / `Delete` | Move to Trash (Delete forever when in Trash) |
| `Shift+Delete` | Delete forever |
| `l` | Apply or remove labels |
| `s` / `u` | Star / toggle unread |
| `r` / `a` / `f` | Reply / Reply All / Forward |
| `c` / `Ctrl+N` | Compose new message |
| `/` / `Ctrl+E` | Search mail |
| `[` | Toggle sidebar |
| `m` / `w` / `d` / `a` / `t` / `n` | Calendar: Month / Week / Day / Agenda / Today / New Event |
| `n` | Contacts: New Contact |
| `Ctrl+,` | Settings |
| `?` | Show or hide shortcuts |
| `Q` / `Ctrl+Q` | Quit |

## Build & Test

```sh
./bin/build
./bin/test -V
cmake --install build --prefix ~/.local
```

Preview with fictional sample data or launch minimized to tray:

```sh
./build/mailien --demo
mailien --background
```

## License

MIT License — see [LICENSE](LICENSE).
