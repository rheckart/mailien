package config

import (
	"crypto/ed25519"
	"crypto/x509"
	"encoding/base64"
	"encoding/pem"
	"errors"
	"fmt"
	"log/slog"
	"net/url"
	"os"
	"strconv"
	"strings"
)

const (
	DefaultAppBaseURL        = "https://mailien-api.caballus.tech"
	DefaultWebBaseURL        = "https://mailien.caballus.tech"
	DefaultPort              = "8080"
	DefaultLogLevel          = "info"
	DefaultGeminiModel       = "gemini-2.5-flash"
	DefaultGeminiBaseURL     = "https://generativelanguage.googleapis.com/v1beta"
	DefaultOpenRouterModel   = "google/gemini-2.5-flash"
	DefaultOpenRouterBaseURL = "https://openrouter.ai/api/v1"
	DefaultAIMonthlyQuotaPro     = 1500
	DefaultSMTPPort              = 587
	DefaultStripeManagedPayments = true
)

// Config holds all validated runtime configuration for mailien-api.
type Config struct {
	AppBaseURL            string
	WebBaseURL            string
	Port                  string
	LogLevel              slog.Level
	DatabaseURL           string
	JWTPrivateKey         ed25519.PrivateKey
	GeminiAPIKey          string
	GeminiModel           string
	GeminiBaseURL         string
	OpenRouterAPIKey      string
	OpenRouterModel       string
	OpenRouterBaseURL     string
	AIMonthlyQuotaPro     int
	StripeSecretKey       string
	StripeWebhookSecret   string
	StripePriceProMonthly string
	StripePriceProAnnual  string
	StripePortalConfigID  string
	StripeManagedPayments bool
	SMTPHost              string
	SMTPPort              int
	SMTPUser              string
	SMTPPass              string
	SMTPFrom              string
}

// Load reads configuration from process environment variables and validates all required settings.
func Load() (Config, error) {
	return LoadFromEnv(os.LookupEnv)
}

// LoadFromEnv loads and validates configuration using the supplied lookup function.
func LoadFromEnv(lookup func(string) (string, bool)) (Config, error) {
	get := func(key string) string {
		v, _ := lookup(key)
		return strings.TrimSpace(v)
	}
	getDefault := func(key, def string) string {
		if v := get(key); v != "" {
			return v
		}
		return def
	}

	var errs []string

	appBaseURL := strings.TrimRight(getDefault("APP_BASE_URL", DefaultAppBaseURL), "/")
	if err := validateHTTPURL("APP_BASE_URL", appBaseURL); err != nil {
		errs = append(errs, err.Error())
	}

	webBaseURL := strings.TrimRight(getDefault("WEB_BASE_URL", DefaultWebBaseURL), "/")
	if err := validateHTTPURL("WEB_BASE_URL", webBaseURL); err != nil {
		errs = append(errs, err.Error())
	}

	portStr := getDefault("PORT", DefaultPort)
	if p, err := strconv.Atoi(portStr); err != nil || p < 1 || p > 65535 {
		errs = append(errs, fmt.Sprintf("PORT must be an integer between 1 and 65535 (got %q)", portStr))
	}

	logLevelStr := strings.ToLower(getDefault("LOG_LEVEL", DefaultLogLevel))
	logLevel, err := parseLogLevel(logLevelStr)
	if err != nil {
		errs = append(errs, err.Error())
	}

	databaseURL := get("DATABASE_URL")
	if databaseURL == "" {
		errs = append(errs, "DATABASE_URL is required")
	}

	jwtKeyRaw := get("JWT_ED25519_PRIVATE_KEY_B64")
	var jwtPriv ed25519.PrivateKey
	if jwtKeyRaw == "" {
		errs = append(errs, "JWT_ED25519_PRIVATE_KEY_B64 is required")
	} else {
		jwtPriv, err = ParseEd25519PrivateKeyB64(jwtKeyRaw)
		if err != nil {
			errs = append(errs, fmt.Sprintf("JWT_ED25519_PRIVATE_KEY_B64 invalid: %v", err))
		}
	}

	geminiAPIKey := get("GEMINI_API_KEY")
	if geminiAPIKey == "" {
		errs = append(errs, "GEMINI_API_KEY is required")
	}
	geminiModel := getDefault("GEMINI_MODEL", DefaultGeminiModel)
	geminiBaseURL := strings.TrimRight(getDefault("GEMINI_BASE_URL", DefaultGeminiBaseURL), "/")
	if err := validateHTTPURL("GEMINI_BASE_URL", geminiBaseURL); err != nil {
		errs = append(errs, err.Error())
	}

	openRouterAPIKey := get("OPENROUTER_API_KEY")
	if openRouterAPIKey == "" {
		errs = append(errs, "OPENROUTER_API_KEY is required")
	}
	openRouterModel := getDefault("OPENROUTER_MODEL", DefaultOpenRouterModel)
	openRouterBaseURL := strings.TrimRight(getDefault("OPENROUTER_BASE_URL", DefaultOpenRouterBaseURL), "/")
	if err := validateHTTPURL("OPENROUTER_BASE_URL", openRouterBaseURL); err != nil {
		errs = append(errs, err.Error())
	}

	quota := DefaultAIMonthlyQuotaPro
	if qRaw := get("AI_MONTHLY_QUOTA_PRO"); qRaw != "" {
		parsed, err := strconv.Atoi(qRaw)
		if err != nil || parsed <= 0 {
			errs = append(errs, fmt.Sprintf("AI_MONTHLY_QUOTA_PRO must be a positive integer (got %q)", qRaw))
		} else {
			quota = parsed
		}
	}

	stripeSecretKey := get("STRIPE_SECRET_KEY")
	if stripeSecretKey == "" {
		errs = append(errs, "STRIPE_SECRET_KEY is required")
	}
	stripeWebhookSecret := get("STRIPE_WEBHOOK_SECRET")
	if stripeWebhookSecret == "" {
		errs = append(errs, "STRIPE_WEBHOOK_SECRET is required")
	}
	stripePriceMonthly := get("STRIPE_PRICE_PRO_MONTHLY")
	if stripePriceMonthly == "" {
		errs = append(errs, "STRIPE_PRICE_PRO_MONTHLY is required")
	}
	stripePriceAnnual := get("STRIPE_PRICE_PRO_ANNUAL")
	if stripePriceAnnual == "" {
		errs = append(errs, "STRIPE_PRICE_PRO_ANNUAL is required")
	}
	stripePortalConfigID := get("STRIPE_PORTAL_CONFIG_ID")
	if stripePortalConfigID == "" {
		errs = append(errs, "STRIPE_PORTAL_CONFIG_ID is required")
	}
	stripeManagedPayments := DefaultStripeManagedPayments
	if mpRaw := get("STRIPE_MANAGED_PAYMENTS"); mpRaw != "" {
		parsed, ok := parseBoolFlag(mpRaw)
		if !ok {
			errs = append(errs, fmt.Sprintf("STRIPE_MANAGED_PAYMENTS must be a boolean (got %q)", mpRaw))
		} else {
			stripeManagedPayments = parsed
		}
	}

	smtpHost := get("SMTP_HOST")
	if smtpHost == "" {
		errs = append(errs, "SMTP_HOST is required")
	}
	smtpPort := DefaultSMTPPort
	if spRaw := get("SMTP_PORT"); spRaw != "" {
		parsed, err := strconv.Atoi(spRaw)
		if err != nil || parsed < 1 || parsed > 65535 {
			errs = append(errs, fmt.Sprintf("SMTP_PORT must be an integer between 1 and 65535 (got %q)", spRaw))
		} else {
			smtpPort = parsed
		}
	}
	smtpUser := get("SMTP_USER")
	if smtpUser == "" {
		errs = append(errs, "SMTP_USER is required")
	}
	smtpPass := get("SMTP_PASS")
	if smtpPass == "" {
		errs = append(errs, "SMTP_PASS is required")
	}
	smtpFrom := get("SMTP_FROM")
	if smtpFrom == "" {
		errs = append(errs, "SMTP_FROM is required")
	}

	if len(errs) > 0 {
		return Config{}, errors.New(strings.Join(errs, "; "))
	}

	return Config{
		AppBaseURL:            appBaseURL,
		WebBaseURL:            webBaseURL,
		Port:                  portStr,
		LogLevel:              logLevel,
		DatabaseURL:           databaseURL,
		JWTPrivateKey:         jwtPriv,
		GeminiAPIKey:          geminiAPIKey,
		GeminiModel:           geminiModel,
		GeminiBaseURL:         geminiBaseURL,
		OpenRouterAPIKey:      openRouterAPIKey,
		OpenRouterModel:       openRouterModel,
		OpenRouterBaseURL:     openRouterBaseURL,
		AIMonthlyQuotaPro:     quota,
		StripeSecretKey:       stripeSecretKey,
		StripeWebhookSecret:   stripeWebhookSecret,
		StripePriceProMonthly: stripePriceMonthly,
		StripePriceProAnnual:  stripePriceAnnual,
		StripePortalConfigID:  stripePortalConfigID,
		StripeManagedPayments: stripeManagedPayments,
		SMTPHost:              smtpHost,
		SMTPPort:              smtpPort,
		SMTPUser:              smtpUser,
		SMTPPass:              smtpPass,
		SMTPFrom:              smtpFrom,
	}, nil
}

// ParseEd25519PrivateKeyB64 decodes a base64-encoded Ed25519 private key PEM
// (or base64-encoded PKCS8 DER / raw 64-byte private key / 32-byte seed).
func ParseEd25519PrivateKeyB64(raw string) (ed25519.PrivateKey, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return nil, errors.New("empty key")
	}

	if strings.Contains(trimmed, "-----BEGIN") {
		return parseEd25519PEM([]byte(trimmed))
	}

	var decoded []byte
	var err error
	for _, enc := range []*base64.Encoding{
		base64.StdEncoding,
		base64.RawStdEncoding,
		base64.URLEncoding,
		base64.RawURLEncoding,
	} {
		decoded, err = enc.DecodeString(trimmed)
		if err == nil {
			break
		}
	}
	if err != nil {
		return nil, fmt.Errorf("base64 decode: %w", err)
	}

	if strings.Contains(string(decoded), "-----BEGIN") {
		return parseEd25519PEM(decoded)
	}

	if key, err := parsePKCS8Ed25519(decoded); err == nil {
		return key, nil
	}

	switch len(decoded) {
	case ed25519.PrivateKeySize:
		return ed25519.PrivateKey(decoded), nil
	case ed25519.SeedSize:
		return ed25519.NewKeyFromSeed(decoded), nil
	default:
		return nil, fmt.Errorf("unsupported decoded key length %d", len(decoded))
	}
}

func parseEd25519PEM(pemBytes []byte) (ed25519.PrivateKey, error) {
	block, _ := pem.Decode(pemBytes)
	if block == nil {
		return nil, errors.New("invalid PEM block")
	}
	return parsePKCS8Ed25519(block.Bytes)
}

func parsePKCS8Ed25519(der []byte) (ed25519.PrivateKey, error) {
	parsed, err := x509.ParsePKCS8PrivateKey(der)
	if err != nil {
		return nil, err
	}
	key, ok := parsed.(ed25519.PrivateKey)
	if !ok {
		return nil, fmt.Errorf("expected Ed25519 private key, got %T", parsed)
	}
	return key, nil
}

func validateHTTPURL(name, raw string) error {
	u, err := url.Parse(raw)
	if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Host == "" {
		return fmt.Errorf("%s must be a valid http/https URL (got %q)", name, raw)
	}
	return nil
}

func parseBoolFlag(raw string) (bool, bool) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "true", "1", "yes":
		return true, true
	case "false", "0", "no":
		return false, true
	default:
		return false, false
	}
}

func parseLogLevel(raw string) (slog.Level, error) {
	switch raw {
	case "debug":
		return slog.LevelDebug, nil
	case "info", "":
		return slog.LevelInfo, nil
	case "warn", "warning":
		return slog.LevelWarn, nil
	case "error":
		return slog.LevelError, nil
	default:
		return slog.LevelInfo, fmt.Errorf("LOG_LEVEL must be one of debug, info, warn, error (got %q)", raw)
	}
}
