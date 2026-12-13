#!/usr/bin/env bash
set -euo pipefail
umask 077

: "${BACKUP_AGE_IDENTITY:?BACKUP_AGE_IDENTITY must be set (path to age private key file)}"

BACKUP_DIR="${BACKUP_DIR:-/var/backups/mailien}"
POSTGRES_CONTAINER="${POSTGRES_CONTAINER:-}"
POSTGRES_USER="${POSTGRES_USER:-postgres}"
DRILL_USE_DOCKER="${DRILL_USE_DOCKER:-0}"

LATEST_DUMP="$(find "$BACKUP_DIR" -maxdepth 1 -type f -name 'mailien-*.dump.age' | sort | tail -n 1)"
if [[ -z "$LATEST_DUMP" ]]; then
  echo "No encrypted backup dumps found in $BACKUP_DIR" >&2
  exit 1
fi

TMP_DIR="$(mktemp -d)"
DRILL_DB="mailien_restore_drill_$$"
DRILL_CONTAINER="mailien-restore-drill-$$"

cleanup() {
  rm -rf "$TMP_DIR"
  if [[ "$DRILL_USE_DOCKER" == "1" ]]; then
    docker rm -f "$DRILL_CONTAINER" >/dev/null 2>&1 || true
  elif [[ -n "$POSTGRES_CONTAINER" ]]; then
    docker exec "$POSTGRES_CONTAINER" psql -U "$POSTGRES_USER" -d postgres -c "DROP DATABASE IF EXISTS ${DRILL_DB};" >/dev/null 2>&1 || true
  else
    sudo -u postgres psql -d postgres -c "DROP DATABASE IF EXISTS ${DRILL_DB};" >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

PLAIN_DUMP="${TMP_DIR}/restore.dump"
age -d -i "$BACKUP_AGE_IDENTITY" "$LATEST_DUMP" > "$PLAIN_DUMP"

if [[ "$DRILL_USE_DOCKER" == "1" ]]; then
  docker run -d --name "$DRILL_CONTAINER" -e POSTGRES_PASSWORD=drillpw -e POSTGRES_DB="$DRILL_DB" postgres:16-alpine >/dev/null
  until docker exec "$DRILL_CONTAINER" pg_isready -U postgres -d "$DRILL_DB" >/dev/null 2>&1; do
    sleep 1
  done
  docker exec "$DRILL_CONTAINER" psql -U postgres -d "$DRILL_DB" -c "CREATE EXTENSION IF NOT EXISTS citext; CREATE EXTENSION IF NOT EXISTS pgcrypto;" >/dev/null
  docker exec -i "$DRILL_CONTAINER" pg_restore -U postgres -d "$DRILL_DB" --no-owner --role=postgres < "$PLAIN_DUMP"
  USER_COUNT="$(docker exec "$DRILL_CONTAINER" psql -U postgres -d "$DRILL_DB" -tAc "SELECT count(*) FROM users;")"
elif [[ -n "$POSTGRES_CONTAINER" ]]; then
  docker exec "$POSTGRES_CONTAINER" psql -U "$POSTGRES_USER" -d postgres -c "CREATE DATABASE ${DRILL_DB};" >/dev/null
  docker exec "$POSTGRES_CONTAINER" psql -U "$POSTGRES_USER" -d "$DRILL_DB" -c "CREATE EXTENSION IF NOT EXISTS citext; CREATE EXTENSION IF NOT EXISTS pgcrypto;" >/dev/null
  docker exec -i "$POSTGRES_CONTAINER" pg_restore -U "$POSTGRES_USER" -d "$DRILL_DB" --no-owner < "$PLAIN_DUMP"
  USER_COUNT="$(docker exec "$POSTGRES_CONTAINER" psql -U "$POSTGRES_USER" -d "$DRILL_DB" -tAc "SELECT count(*) FROM users;")"
else
  sudo -u postgres createdb "$DRILL_DB"
  sudo -u postgres psql -d "$DRILL_DB" -c "CREATE EXTENSION IF NOT EXISTS citext; CREATE EXTENSION IF NOT EXISTS pgcrypto;" >/dev/null
  sudo -u postgres pg_restore -d "$DRILL_DB" --no-owner "$PLAIN_DUMP"
  USER_COUNT="$(sudo -u postgres psql -d "$DRILL_DB" -tAc "SELECT count(*) FROM users;")"
fi

echo "Restore drill passed for ${LATEST_DUMP}: users count = ${USER_COUNT}"
