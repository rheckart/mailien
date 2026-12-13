-- One-time PostgreSQL superuser provisioning for Mailien Cloud.
-- Replace <generate-32-byte-hex> with a strong random password (e.g. `openssl rand -hex 32`)
-- before running as the PostgreSQL superuser on the VPS.

CREATE ROLE mailien_app WITH LOGIN PASSWORD '<generate-32-byte-hex>'
  NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT;

CREATE DATABASE mailien_cloud OWNER mailien_app;
REVOKE ALL ON DATABASE mailien_cloud FROM PUBLIC;
GRANT CONNECT ON DATABASE mailien_cloud TO mailien_app;

\c mailien_cloud
CREATE EXTENSION IF NOT EXISTS citext;
CREATE EXTENSION IF NOT EXISTS pgcrypto;
