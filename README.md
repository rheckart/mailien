<img src="assets/icon.svg" width="64" height="64" alt="">

# Mailien

A native, keyboard-first email client for Omarchy Linux (C++ / Qt 6 Quick / Qt WebEngine), built with an Omamail-inspired flat UI and direct server-verified sync for Fastmail and Gmail.

## Phase 1 Capabilities (Mail)

- **Fastmail via JMAP:** Uses a Fastmail JMAP API Token (`Bearer`), loads all system mailboxes and custom labels (`mailboxIds`), supports nested labels and aliases (`Identity/get`), real-time SSE `EventSource` push, and Labels-mode Archive (preserves custom labels; files unlabelled mail in Archive) and atomic Trash/Purge. Also stores an optional CalDAV/CardDAV App Password in the same account for Phase 2.
- **Gmail (two ways):**
  - **Own Google Cloud Desktop OAuth client:** Import `client_secret.json`, sign in locally over loopback PKCE (`gmail.modify`, `gmail.send`, `gmail.settings.basic`), and sync labels, Send-As aliases, history deltas, and threads without Google app-block screens.
  - **App Password (IMAP + SMTP):** Zero Cloud setup via TLS IMAP (`X-GM-LABELS`, `X-GM-THRID`, `X-GM-MSGID`, `IDLE`) and SMTP, with proper Gmail IMAP archive (`INBOX` `\Deleted` + `UID EXPUNGE`).
- **Explicit server verification:** Pending operations persist in SQLite (`outbox_ops`). Network errors queue and retry; server rejections roll back local state and surface an error banner.
- **Privacy & security:** Credentials stored in the OS Secret Service (`libsecret`), HTML sanitized, JavaScript disabled in the reader, and remote images blocked by default with one-click per-thread loading.
- **Live Omarchy integration:** Follows `~/.local/state/omarchy/current/theme/colors.toml`, `shell.toml` font settings, Hyprland window rounding, Omarchy language selection, desktop notifications, `mailto:` links, and optional `SUPER+SHIFT+E` Hyprland binding.

## Keyboard Shortcuts

| Key | Action |
| --- | --- |
| `j` / `k` | Next / previous conversation |
| `e` | Archive conversation (keeps custom labels) |
| `#` / `Delete` | Move to Trash (Delete forever when in Trash) |
| `Shift+Delete` | Delete forever |
| `l` | Apply or remove labels |
| `s` / `u` | Star / toggle unread |
| `r` / `a` / `f` | Reply / Reply All / Forward |
| `c` / `Ctrl+N` | Compose new message |
| `/` / `Ctrl+E` | Search mail |
| `[` | Toggle sidebar |
| `Ctrl+,` | Settings |
| `?` | Show or hide shortcuts |
| `Q` / `Ctrl+Q` | Quit |

## Build & Test

```sh
./bin/build
./bin/test -V
cmake --install build --prefix ~/.local
```

Preview with fictional sample mail:

```sh
./build/mailien --demo
```
