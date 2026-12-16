package config

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"encoding/base64"
	"encoding/pem"
	"log/slog"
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
