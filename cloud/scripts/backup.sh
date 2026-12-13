#!/usr/bin/env bash
set -euo pipefail
umask 077

: "${BACKUP_AGE_PUBLIC_KEY:?BACKUP_AGE_PUBLIC_KEY must be set (age recipient public key)}"

BACKUP_DIR="${BACKUP_DIR:-/var/backups/mailien}"
POSTGRES_DB="${POSTGRES_DB:-mailien_cloud}"
POSTGRES_CONTAINER="${POSTGRES_CONTAINER:-}"
POSTGRES_USER="${POSTGRES_USER:-postgres}"
RCLONE_DEST="${RCLONE_DEST:-b2:mailien-backups/}"
RETENTION_DAYS="${RETENTION_DAYS:-14}"

mkdir -p "$BACKUP_DIR"

STAMP="$(date -u +%F)"
OUT_FILE="${BACKUP_DIR}/mailien-${STAMP}.dump.age"
TMP_FILE="${OUT_FILE}.tmp.$$"
trap 'rm -f "$TMP_FILE"' EXIT

dump_db() {
  if [[ -n "$POSTGRES_CONTAINER" ]]; then
    docker exec "$POSTGRES_CONTAINER" pg_dump -U "$POSTGRES_USER" -Fc "$POSTGRES_DB"
  else
    sudo -u postgres pg_dump -Fc "$POSTGRES_DB"
  fi
}

dump_db | age -r "$BACKUP_AGE_PUBLIC_KEY" > "$TMP_FILE"
mv "$TMP_FILE" "$OUT_FILE"

if command -v rclone >/dev/null 2>&1 && [[ -n "$RCLONE_DEST" ]]; then
  rclone copy "$BACKUP_DIR/" "$RCLONE_DEST" --include '*.dump.age' --max-age 2d
fi

find "$BACKUP_DIR" -maxdepth 1 -type f -name 'mailien-*.dump.age' -mtime "+${RETENTION_DAYS}" -delete

echo "Backup succeeded: ${OUT_FILE}"
