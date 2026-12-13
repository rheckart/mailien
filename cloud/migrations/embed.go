package migrations

import _ "embed"

// InitSQL holds the embedded PostgreSQL schema initialization script (001_init.sql).
//
//go:embed 001_init.sql
var InitSQL string
