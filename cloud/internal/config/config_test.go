package config

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"encoding/base64"
	"encoding/pem"
	"log/slog"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func generateTestKeyB64(t *testing.T) (ed25519.PrivateKey, string) {
	t.Helper()
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("GenerateKey: %v", err)
	}
	der, err := x509.MarshalPKCS8PrivateKey(priv)
	if err != nil {
		t.Fatalf("MarshalPKCS8PrivateKey: %v", err)
	}
	pemBytes := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: der})
	return priv, base64.StdEncoding.EncodeToString(pemBytes)
}

func validEnvMap(keyB64 string) map[string]string {
	return map[string]string{
		"APP_BASE_URL":                "https://mailien-api.caballus.tech/",
		"WEB_BASE_URL":                "https://mailien.caballus.tech/",
		"PORT":                        "8080",
		"LOG_LEVEL":                   "debug",
		"DATABASE_URL":                "postgres://mailien_app:secret@localhost:5432/mailien_cloud?sslmode=disable",
		"JWT_ED25519_PRIVATE_KEY_B64": keyB64,
		"GEMINI_API_KEY":              "gem-key",
		"GEMINI_MODEL":                "gemini-2.5-flash",
		"OPENROUTER_API_KEY":          "or-key",
		"OPENROUTER_MODEL":            "google/gemini-2.5-flash",
		"AI_MONTHLY_QUOTA_PRO":        "1500",
		"STRIPE_SECRET_KEY":           "sk_test_123",
		"STRIPE_WEBHOOK_SECRET":       "whsec_123",
		"STRIPE_PRICE_PRO_MONTHLY":    "price_m",
		"STRIPE_PRICE_PRO_ANNUAL":     "price_y",
		"STRIPE_PORTAL_CONFIG_ID":     "bpc_123",
		"SMTP_HOST":                   "smtp.resend.com",
		"SMTP_PORT":                   "587",
		"SMTP_USER":                   "resend",
		"SMTP_PASS":                   "re_123",
		"SMTP_FROM":                   "Mailien <auth@mailien.caballus.tech>",
	}
}

func TestLoadFromEnv_Valid(t *testing.T) {
	priv, keyB64 := generateTestKeyB64(t)
	env := validEnvMap(keyB64)

	cfg, err := LoadFromEnv(func(k string) (string, bool) {
		v, ok := env[k]
		return v, ok
	})
	if err != nil {
		t.Fatalf("expected valid config, got error: %v", err)
	}
	if cfg.AppBaseURL != "https://mailien-api.caballus.tech" {
		t.Fatalf("unexpected AppBaseURL: %q", cfg.AppBaseURL)
	}
	if cfg.WebBaseURL != "https://mailien.caballus.tech" {
		t.Fatalf("unexpected WebBaseURL: %q", cfg.WebBaseURL)
	}
	if cfg.LogLevel != slog.LevelDebug {
		t.Fatalf("expected debug log level, got %v", cfg.LogLevel)
	}
	if !cfg.JWTPrivateKey.Equal(priv) {
		t.Fatal("decoded JWTPrivateKey does not match generated key")
	}
	if cfg.AIMonthlyQuotaPro != 1500 || cfg.SMTPPort != 587 {
		t.Fatalf("unexpected numeric defaults: quota=%d smtpPort=%d", cfg.AIMonthlyQuotaPro, cfg.SMTPPort)
	}
	if !cfg.StripeManagedPayments {
		t.Fatal("expected StripeManagedPayments default to true")
	}

	env["STRIPE_MANAGED_PAYMENTS"] = "false"
	cfg, err = LoadFromEnv(func(k string) (string, bool) {
		v, ok := env[k]
		return v, ok
	})
	if err != nil || cfg.StripeManagedPayments {
		t.Fatalf("expected StripeManagedPayments=false when overridden, err=%v val=%v", err, cfg.StripeManagedPayments)
	}

	env["STRIPE_MANAGED_PAYMENTS"] = "invalid"
	if _, err := LoadFromEnv(func(k string) (string, bool) {
		v, ok := env[k]
		return v, ok
	}); err == nil || !strings.Contains(err.Error(), "STRIPE_MANAGED_PAYMENTS") {
		t.Fatalf("expected error on invalid STRIPE_MANAGED_PAYMENTS, got %v", err)
	}
}

func TestLoadFromEnv_DefaultsAndErrors(t *testing.T) {
	_, err := LoadFromEnv(func(string) (string, bool) { return "", false })
	if err == nil {
		t.Fatal("expected error for empty environment")
	}
	msg := err.Error()
	for _, want := range []string{
		"DATABASE_URL",
		"JWT_ED25519_PRIVATE_KEY_B64",
		"GEMINI_API_KEY",
		"OPENROUTER_API_KEY",
		"STRIPE_SECRET_KEY",
		"STRIPE_PORTAL_CONFIG_ID",
		"SMTP_HOST",
	} {
		if !strings.Contains(msg, want) {
			t.Errorf("expected error mentioning %s, got %s", want, msg)
		}
	}
}

func TestParseEd25519PrivateKeyB64_Formats(t *testing.T) {
	priv, pemB64 := generateTestKeyB64(t)
	if k, err := ParseEd25519PrivateKeyB64(pemB64); err != nil || !k.Equal(priv) {
		t.Fatalf("PEM base64 parse failed: %v", err)
	}
	rawSeedB64 := base64.StdEncoding.EncodeToString(priv.Seed())
	if k, err := ParseEd25519PrivateKeyB64(rawSeedB64); err != nil || !k.Equal(priv) {
		t.Fatalf("seed base64 parse failed: %v", err)
	}
	if _, err := ParseEd25519PrivateKeyB64("not-valid-base64!!!"); err == nil {
		t.Fatal("expected error on invalid base64")
	}
}

func mapLookup(env map[string]string) func(string) (string, bool) {
	return func(k string) (string, bool) {
		v, ok := env[k]
		return v, ok
	}
}

func TestLoadFromEnv_SelfHostedMinimalDefaultsAndAutoKey(t *testing.T) {
	dataDir := filepath.Join(t.TempDir(), "nested-data")
	env := map[string]string{
		"SELF_HOSTED":    "true",
		"DATABASE_URL":   "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"ALLOWED_EMAILS": " Alice@Example.com , bob@example.com, alice@example.com ",
		"DATA_DIR":       dataDir,
	}

	cfg, err := LoadFromEnv(mapLookup(env))
	if err != nil {
		t.Fatalf("expected valid self-hosted config, got error: %v", err)
	}
	if !cfg.SelfHosted || cfg.AllowOpenRegistration {
		t.Fatalf("unexpected flags: selfHosted=%v allowOpen=%v", cfg.SelfHosted, cfg.AllowOpenRegistration)
	}
	wantEmails := []string{"alice@example.com", "bob@example.com"}
	if !reflect.DeepEqual(cfg.AllowedEmails, wantEmails) {
		t.Fatalf("expected AllowedEmails=%v, got %v", wantEmails, cfg.AllowedEmails)
	}
	if cfg.AppBaseURL != "http://localhost:8080" || cfg.WebBaseURL != "http://localhost:8080" {
		t.Fatalf("unexpected self-hosted URLs: app=%q web=%q", cfg.AppBaseURL, cfg.WebBaseURL)
	}
	if cfg.SMTPMode != SMTPModeLog {
		t.Fatalf("expected SMTPMode=%q, got %q", SMTPModeLog, cfg.SMTPMode)
	}
	if cfg.AIMonthlyQuotaPro != DefaultAIMonthlyQuotaSelfHosted {
		t.Fatalf("expected quota=%d, got %d", DefaultAIMonthlyQuotaSelfHosted, cfg.AIMonthlyQuotaPro)
	}
	if !cfg.JWTKeyAutoGenerated || len(cfg.JWTPrivateKey) == 0 {
		t.Fatalf("expected auto-generated JWT key on first load, generated=%v keyLen=%d", cfg.JWTKeyAutoGenerated, len(cfg.JWTPrivateKey))
	}

	keyPath := filepath.Join(dataDir, "jwt_ed25519.pem")
	info, err := os.Stat(keyPath)
	if err != nil {
		t.Fatalf("stat %s: %v", keyPath, err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("expected 0600 permissions on %s, got %o", keyPath, info.Mode().Perm())
	}

	// Second load reuses persisted key and reports JWTKeyAutoGenerated=false.
	cfg2, err := LoadFromEnv(mapLookup(env))
	if err != nil {
		t.Fatalf("second load failed: %v", err)
	}
	if cfg2.JWTKeyAutoGenerated {
		t.Fatal("expected JWTKeyAutoGenerated=false when loading existing key file")
	}
	if !cfg2.JWTPrivateKey.Equal(cfg.JWTPrivateKey) {
		t.Fatal("reloaded JWT key does not match first generated key")
	}
}

func TestLoadFromEnv_SelfHostedURLsAndCustomPort(t *testing.T) {
	dataDir := t.TempDir()
	env := map[string]string{
		"SELF_HOSTED":    "true",
		"PORT":           "9090",
		"DATABASE_URL":   "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"ALLOWED_EMAILS": "user@example.com",
		"DATA_DIR":       dataDir,
	}
	cfg, err := LoadFromEnv(mapLookup(env))
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if cfg.AppBaseURL != "http://localhost:9090" || cfg.WebBaseURL != "http://localhost:9090" {
		t.Fatalf("unexpected URLs for custom port: app=%q web=%q", cfg.AppBaseURL, cfg.WebBaseURL)
	}

	env["APP_BASE_URL"] = "https://sync.example.com/"
	cfg, err = LoadFromEnv(mapLookup(env))
	if err != nil {
		t.Fatalf("unexpected error with custom APP_BASE_URL: %v", err)
	}
	if cfg.AppBaseURL != "https://sync.example.com" || cfg.WebBaseURL != "https://sync.example.com" {
		t.Fatalf("expected WEB_BASE_URL to inherit APP_BASE_URL, got app=%q web=%q", cfg.AppBaseURL, cfg.WebBaseURL)
	}
}

func TestLoadFromEnv_SelfHostedSecurityGuardAndEmailValidation(t *testing.T) {
	dataDir := t.TempDir()
	_, err := LoadFromEnv(mapLookup(map[string]string{
		"SELF_HOSTED":  "true",
		"DATABASE_URL": "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"DATA_DIR":     dataDir,
	}))
	if err == nil || !strings.Contains(err.Error(), "ALLOWED_EMAILS") {
		t.Fatalf("expected error requiring ALLOWED_EMAILS or ALLOW_OPEN_REGISTRATION, got: %v", err)
	}

	// Open registration explicitly enabled succeeds with empty allowlist.
	cfg, err := LoadFromEnv(mapLookup(map[string]string{
		"SELF_HOSTED":             "true",
		"ALLOW_OPEN_REGISTRATION": "true",
		"DATABASE_URL":            "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"DATA_DIR":                dataDir,
	}))
	if err != nil {
		t.Fatalf("expected open registration config to succeed, got: %v", err)
	}
	if !cfg.AllowOpenRegistration || len(cfg.AllowedEmails) != 0 {
		t.Fatalf("unexpected open registration config: %+v", cfg)
	}

	// Invalid email in ALLOWED_EMAILS fails validation.
	_, err = LoadFromEnv(mapLookup(map[string]string{
		"SELF_HOSTED":    "true",
		"DATABASE_URL":   "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"ALLOWED_EMAILS": "valid@example.com, not-an-email",
		"DATA_DIR":       dataDir,
	}))
	if err == nil || !strings.Contains(err.Error(), "ALLOWED_EMAILS") {
		t.Fatalf("expected error for invalid ALLOWED_EMAILS entry, got: %v", err)
	}
}

func TestLoadFromEnv_SMTPModes(t *testing.T) {
	_, keyB64 := generateTestKeyB64(t)
	hosted := validEnvMap(keyB64)
	hosted["SMTP_MODE"] = "log"
	if _, err := LoadFromEnv(mapLookup(hosted)); err == nil || !strings.Contains(err.Error(), "SMTP_MODE") {
		t.Fatalf("expected hosted mode to reject SMTP_MODE=log, got: %v", err)
	}

	// Self-hosted with SMTP_HOST allows empty SMTP_USER/SMTP_PASS for local relays.
	dataDir := t.TempDir()
	cfg, err := LoadFromEnv(mapLookup(map[string]string{
		"SELF_HOSTED":    "true",
		"DATABASE_URL":   "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"ALLOWED_EMAILS": "user@example.com",
		"DATA_DIR":       dataDir,
		"SMTP_HOST":      "mailpit",
		"SMTP_FROM":      "Mailien <noreply@example.com>",
	}))
	if err != nil {
		t.Fatalf("expected unauthenticated local SMTP config to succeed, got: %v", err)
	}
	if cfg.SMTPMode != SMTPModeSMTP {
		t.Fatalf("expected SMTPMode=%q when SMTP_HOST is set, got %q", SMTPModeSMTP, cfg.SMTPMode)
	}

	// Self-hosted SMTP mode still requires SMTP_HOST and SMTP_FROM.
	_, err = LoadFromEnv(mapLookup(map[string]string{
		"SELF_HOSTED":    "true",
		"DATABASE_URL":   "postgres://mailien:secret@postgres:5432/mailien_cloud?sslmode=disable",
		"ALLOWED_EMAILS": "user@example.com",
		"DATA_DIR":       dataDir,
		"SMTP_MODE":      "smtp",
	}))
	if err == nil || !strings.Contains(err.Error(), "SMTP_HOST") || !strings.Contains(err.Error(), "SMTP_FROM") {
		t.Fatalf("expected SMTP_HOST and SMTP_FROM errors, got: %v", err)
	}
}

func TestLoadOrCreateEd25519KeyFile_CorruptExistingFileErrors(t *testing.T) {
	path := filepath.Join(t.TempDir(), "jwt_ed25519.pem")
	if err := os.WriteFile(path, []byte("not a valid pem"), 0o600); err != nil {
		t.Fatalf("write corrupt file: %v", err)
	}
	if _, _, err := LoadOrCreateEd25519KeyFile(path); err == nil {
		t.Fatal("expected error when loading corrupt PEM key file")
	}
}
