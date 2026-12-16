package auth

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"log/slog"
	"math/big"
	"net/http"
	"net/mail"
	"net/url"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/google/uuid"
	"github.com/lestrrat-go/jwx/v2/jwa"
	"github.com/lestrrat-go/jwx/v2/jwt"
	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/mailer"
	"github.com/rheckart/mailien/cloud/internal/store"
)

const (
	AccessTokenTTL    = 15 * time.Minute
	RefreshTokenTTL   = 90 * 24 * time.Hour
	ChallengeTTL      = 10 * time.Minute
	ChallengeMaxTries = 5
	StartRateLimit    = 5
	StartRateWindow   = time.Hour
	MaxAuthBodyBytes  = 8 * 1024
)

// Service implements authentication handlers, JWT signing/verification, and session rotation.
type Service struct {
	store          store.Store
	mailer         mailer.Mailer
	privKey        ed25519.PrivateKey
	pubKey         ed25519.PublicKey
	issuer         string
	webBaseURL     string
	aiMonthlyQuota int
	selfHosted     bool
	allowedEmails  map[string]struct{}
	aiDisabled     bool
	startLimiter   *SlidingWindowLimiter
	logger         *slog.Logger
	nowFunc        func() time.Time
}

// Config configures the auth Service.
type Config struct {
	Store          store.Store
	Mailer         mailer.Mailer
	PrivateKey     ed25519.PrivateKey
	Issuer         string
	WebBaseURL     string
	AIMonthlyQuota int
	SelfHosted     bool
	AllowedEmails  []string
	AIDisabled     bool
	Logger         *slog.Logger
	NowFunc        func() time.Time
}

// NewService creates a new auth Service.
func NewService(cfg Config) (*Service, error) {
	if cfg.Store == nil {
		return nil, errors.New("auth store is required")
	}
	if len(cfg.PrivateKey) != ed25519.PrivateKeySize {
		return nil, errors.New("valid Ed25519 private key is required")
	}
	pub, ok := cfg.PrivateKey.Public().(ed25519.PublicKey)
	if !ok {
		return nil, errors.New("failed to derive Ed25519 public key")
	}
	nowFn := cfg.NowFunc
	if nowFn == nil {
		nowFn = func() time.Time { return time.Now().UTC() }
	}
	logger := cfg.Logger
	if logger == nil {
		logger = slog.Default()
	}
	issuer := strings.TrimRight(cfg.Issuer, "/")
	if issuer == "" {
		issuer = "mailien-cloud"
	}
	var allowedEmails map[string]struct{}
	if len(cfg.AllowedEmails) > 0 {
		allowedEmails = make(map[string]struct{}, len(cfg.AllowedEmails))
		for _, raw := range cfg.AllowedEmails {
			if norm, err := normalizeEmail(raw); err == nil {
				allowedEmails[norm] = struct{}{}
			} else if trimmed := strings.ToLower(strings.TrimSpace(raw)); trimmed != "" {
				allowedEmails[trimmed] = struct{}{}
			}
		}
	}
	return &Service{
		store:          cfg.Store,
		mailer:         cfg.Mailer,
		privKey:        cfg.PrivateKey,
		pubKey:         pub,
		issuer:         issuer,
		webBaseURL:     strings.TrimRight(cfg.WebBaseURL, "/"),
		aiMonthlyQuota: cfg.AIMonthlyQuota,
		selfHosted:     cfg.SelfHosted,
		allowedEmails:  allowedEmails,
		aiDisabled:     cfg.AIDisabled,
		startLimiter:   NewSlidingWindowLimiter(StartRateLimit, StartRateWindow),
		logger:         logger,
		nowFunc:        nowFn,
	}, nil
}

// RequireAuth middleware verifies the Bearer Ed25519 JWT and stores user_id in context.
func (s *Service) RequireAuth(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		authz := strings.TrimSpace(r.Header.Get("Authorization"))
		if len(authz) < 8 || !strings.EqualFold(authz[:7], "Bearer ") {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Missing or malformed Bearer token.", 0)
			return
		}
		tokenStr := strings.TrimSpace(authz[7:])
		if tokenStr == "" {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Missing Bearer token.", 0)
			return
		}
		uid, err := s.VerifyAccessToken(tokenStr)
		if err != nil {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Invalid or expired access token.", 0)
			return
		}
		next.ServeHTTP(w, r.WithContext(httpx.WithUserID(r.Context(), uid)))
	})
}

// SignAccessToken signs an EdDSA JWT with 15-minute TTL.
func (s *Service) SignAccessToken(user store.User, sub store.Subscription, now time.Time) (string, error) {
	tok, err := jwt.NewBuilder().
		Issuer(s.issuer).
		Subject(user.ID.String()).
		JwtID(uuid.NewString()).
		IssuedAt(now).
		Expiration(now.Add(AccessTokenTTL)).
		Claim("plan", sub.PlanTier).
		Claim("status", sub.Status).
		Claim("entitled_until", entitledUntilUnix(sub)).
		Build()
	if err != nil {
		return "", fmt.Errorf("build jwt: %w", err)
	}
	signed, err := jwt.Sign(tok, jwt.WithKey(jwa.EdDSA, s.privKey))
	if err != nil {
		return "", fmt.Errorf("sign jwt: %w", err)
	}
	return string(signed), nil
}

// VerifyAccessToken validates the Ed25519 JWT signature and expiration and returns the subject UUID.
func (s *Service) VerifyAccessToken(tokenStr string) (uuid.UUID, error) {
	now := s.nowFunc()
	tok, err := jwt.Parse(
		[]byte(tokenStr),
		jwt.WithKey(jwa.EdDSA, s.pubKey),
		jwt.WithValidate(true),
		jwt.WithClock(jwt.ClockFunc(func() time.Time { return now })),
	)
	if err != nil {
		return uuid.Nil, err
	}
	uid, err := uuid.Parse(tok.Subject())
	if err != nil || uid == uuid.Nil {
		return uuid.Nil, errors.New("invalid jwt sub")
	}
	return uid, nil
}

type startRequest struct {
	Email string `json:"email"`
}

type startResponse struct {
	ChallengeID  string `json:"challenge_id"`
	ExpiresInSec int    `json:"expires_in_sec"`
}

// HandleStart implements POST /v1/auth/start.
func (s *Service) HandleStart(w http.ResponseWriter, r *http.Request) {
	var req startRequest
	if err := httpx.ReadJSONLimited(w, r, MaxAuthBodyBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	email, err := normalizeEmail(req.Email)
	if err != nil {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_email", "Please provide a valid email address.", 0)
		return
	}
	if !s.isEmailAllowed(email) {
		writeEmailNotAllowed(w)
		return
	}

	now := s.nowFunc()
	clientIP := httpx.ClientIP(r)
	if ok, retryAfter := s.startLimiter.AllowPair("ip:"+clientIP, "email:"+email, now); !ok {
		httpx.WriteError(w, http.StatusTooManyRequests, "rate_limited", "Too many verification requests. Please wait before trying again.", retryAfter)
		return
	}

	code, err := generate6DigitOTP()
	if err != nil {
		s.logger.Error("generate otp failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to generate verification code.", 0)
		return
	}
	rawToken, err := generateRandomToken(32)
	if err != nil {
		s.logger.Error("generate magic token failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to generate verification token.", 0)
		return
	}

	codeHash := sha256Bytes(code)
	tokenHash := sha256Bytes(rawToken)
	expiresAt := now.Add(ChallengeTTL)

	ch, err := s.store.CreateAuthChallenge(r.Context(), email, codeHash, tokenHash, expiresAt)
	if err != nil {
		s.logger.Error("create auth challenge failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to create verification challenge.", 0)
		return
	}

	magicURL := s.buildMagicLink(ch.ID.String(), rawToken)
	if s.mailer != nil {
		if err := s.mailer.SendAuthChallenge(r.Context(), email, ch.ID.String(), code, magicURL); err != nil {
			s.logger.Error("send auth email failed", "challenge_id", ch.ID.String(), "error", err)
			httpx.WriteError(w, http.StatusBadGateway, "email_delivery_failed", "Unable to send verification email right now.", 0)
			return
		}
	}

	httpx.WriteJSON(w, http.StatusAccepted, startResponse{
		ChallengeID:  ch.ID.String(),
		ExpiresInSec: int(ChallengeTTL.Seconds()),
	})
}

type verifyRequest struct {
	ChallengeID string `json:"challenge_id"`
	Code        string `json:"code"`
	Token       string `json:"token"`
	DeviceID    string `json:"device_id"`
	DeviceName  string `json:"device_name"`
}

type authSessionUser struct {
	ID               string `json:"id"`
	Email            string `json:"email"`
	Plan             string `json:"plan"`
	Status           string `json:"status"`
	CurrentPeriodEnd *int64 `json:"current_period_end"`
	GraceUntil       *int64 `json:"grace_until"`
}

type authSessionResponse struct {
	AccessToken  string          `json:"access_token"`
	ExpiresInSec int             `json:"expires_in_sec"`
	RefreshToken string          `json:"refresh_token"`
	User         authSessionUser `json:"user"`
}

// HandleVerify implements POST /v1/auth/verify.
func (s *Service) HandleVerify(w http.ResponseWriter, r *http.Request) {
	var req verifyRequest
	if err := httpx.ReadJSONLimited(w, r, MaxAuthBodyBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	code := strings.TrimSpace(req.Code)
	token := strings.TrimSpace(req.Token)
	if code == "" && token == "" {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Either code or token is required.", 0)
		return
	}

	var challengeIDPtr *uuid.UUID
	if cidStr := strings.TrimSpace(req.ChallengeID); cidStr != "" {
		cid, err := uuid.Parse(cidStr)
		if err != nil {
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid challenge_id.", 0)
			return
		}
		challengeIDPtr = &cid
	} else if token == "" {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "challenge_id is required when verifying by code.", 0)
		return
	}

	devIDRaw := strings.TrimSpace(req.DeviceID)
	if devIDRaw == "" {
		devIDRaw = strings.TrimSpace(r.Header.Get("X-Device-Id"))
	}
	deviceID, err := uuid.Parse(devIDRaw)
	if err != nil || deviceID == uuid.Nil {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Valid device_id UUID is required.", 0)
		return
	}

	deviceName := truncateRunes(strings.TrimSpace(req.DeviceName), 128)

	var codeHash, tokenHash []byte
	if code != "" {
		codeHash = sha256Bytes(code)
	}
	if token != "" {
		tokenHash = sha256Bytes(token)
	}

	refreshPlain, err := generateRefreshToken()
	if err != nil {
		s.logger.Error("generate refresh token failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to create session.", 0)
		return
	}
	now := s.nowFunc()
	user, sub, _, err := s.store.VerifyAuthChallenge(
		r.Context(),
		challengeIDPtr,
		codeHash,
		tokenHash,
		ChallengeMaxTries,
		deviceID,
		deviceName,
		sha256Bytes(refreshPlain),
		now.Add(RefreshTokenTTL),
		now,
	)
	if err != nil {
		s.writeAuthStoreError(w, err)
		return
	}
	if !s.isEmailAllowed(user.Email) {
		_ = s.store.RevokeRefreshToken(r.Context(), user.ID, sha256Bytes(refreshPlain), false, now)
		writeEmailNotAllowed(w)
		return
	}
	if s.selfHosted {
		sub = billing.SelfHostedSubscription(user.ID)
	}

	accessJWT, err := s.SignAccessToken(user, sub, now)
	if err != nil {
		s.logger.Error("sign jwt failed", "user_id", user.ID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to sign access token.", 0)
		return
	}

	httpx.WriteJSON(w, http.StatusOK, buildAuthSessionResponse(accessJWT, refreshPlain, user, sub))
}

type refreshRequest struct {
	RefreshToken string `json:"refresh_token"`
	DeviceID     string `json:"device_id"`
}

// HandleRefresh implements POST /v1/auth/refresh.
func (s *Service) HandleRefresh(w http.ResponseWriter, r *http.Request) {
	var req refreshRequest
	if err := httpx.ReadJSONLimited(w, r, MaxAuthBodyBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	oldPlain := strings.TrimSpace(req.RefreshToken)
	if !strings.HasPrefix(oldPlain, "mlr_") || len(oldPlain) < 20 {
		httpx.WriteError(w, http.StatusUnauthorized, "invalid_token", "Invalid refresh token.", 0)
		return
	}

	var deviceIDPtr *uuid.UUID
	devRaw := strings.TrimSpace(req.DeviceID)
	if devRaw == "" {
		devRaw = strings.TrimSpace(r.Header.Get("X-Device-Id"))
	}
	if devRaw != "" {
		parsed, err := uuid.Parse(devRaw)
		if err != nil {
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid device_id UUID.", 0)
			return
		}
		deviceIDPtr = &parsed
	}

	newPlain, err := generateRefreshToken()
	if err != nil {
		s.logger.Error("generate refresh token failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to rotate refresh token.", 0)
		return
	}

	now := s.nowFunc()
	user, sub, _, err := s.store.RotateRefreshToken(
		r.Context(),
		sha256Bytes(oldPlain),
		deviceIDPtr,
		sha256Bytes(newPlain),
		now.Add(RefreshTokenTTL),
		now,
	)
	if err != nil {
		switch {
		case errors.Is(err, store.ErrTokenReused):
			httpx.WriteError(w, http.StatusUnauthorized, "token_reused", "Refresh token reuse detected; session family revoked.", 0)
		case errors.Is(err, store.ErrTokenExpired):
			httpx.WriteError(w, http.StatusUnauthorized, "token_expired", "Refresh token expired.", 0)
		case errors.Is(err, store.ErrAccountDeleted):
			httpx.WriteError(w, http.StatusForbidden, "account_deleted", "Account is deleted.", 0)
		case errors.Is(err, store.ErrNotFound):
			httpx.WriteError(w, http.StatusUnauthorized, "invalid_token", "Invalid refresh token.", 0)
		default:
			s.logger.Error("rotate refresh token failed", "error", err)
			httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to refresh session.", 0)
		}
		return
	}
	if !s.isEmailAllowed(user.Email) {
		_ = s.store.RevokeRefreshToken(r.Context(), user.ID, sha256Bytes(newPlain), false, now)
		writeEmailNotAllowed(w)
		return
	}
	if s.selfHosted {
		sub = billing.SelfHostedSubscription(user.ID)
	}

	accessJWT, err := s.SignAccessToken(user, sub, now)
	if err != nil {
		s.logger.Error("sign jwt failed", "user_id", user.ID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to sign access token.", 0)
		return
	}

	httpx.WriteJSON(w, http.StatusOK, buildAuthSessionResponse(accessJWT, newPlain, user, sub))
}

type logoutRequest struct {
	RefreshToken string `json:"refresh_token"`
	AllDevices   bool   `json:"all_devices"`
}

// HandleLogout implements POST /v1/auth/logout.
func (s *Service) HandleLogout(w http.ResponseWriter, r *http.Request) {
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	var req logoutRequest
	if r.Body != nil && r.ContentLength != 0 {
		if err := httpx.ReadJSONLimited(w, r, MaxAuthBodyBytes, &req); err != nil {
			if errors.Is(err, httpx.ErrPayloadTooLarge) {
				httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
				return
			}
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
			return
		}
	}

	var tokenHash []byte
	if rt := strings.TrimSpace(req.RefreshToken); rt != "" {
		tokenHash = sha256Bytes(rt)
	}
	if err := s.store.RevokeRefreshToken(r.Context(), userID, tokenHash, req.AllDevices, s.nowFunc()); err != nil {
		s.logger.Error("logout revoke failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to revoke session.", 0)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

type meResponse struct {
	User         meUser         `json:"user"`
	Subscription meSubscription `json:"subscription"`
	AIUsage      meAIUsage      `json:"ai_usage"`
	Sync         meSync         `json:"sync"`
}

type meUser struct {
	ID    string `json:"id"`
	Email string `json:"email"`
}

type meSubscription struct {
	Plan              string `json:"plan"`
	Status            string `json:"status"`
	CancelAtPeriodEnd bool   `json:"cancel_at_period_end"`
	CurrentPeriodEnd  *int64 `json:"current_period_end"`
	GraceUntil        *int64 `json:"grace_until"`
}

type meAIUsage struct {
	Period string `json:"period"`
	Used   int    `json:"used"`
	Limit  int    `json:"limit"`
}

type meSync struct {
	LatestSeq     int64 `json:"latest_seq"`
	KeyVersion    int16 `json:"key_version"`
	SnapshotBytes int   `json:"snapshot_bytes"`
}

// HandleMe implements GET /v1/auth/me.
func (s *Service) HandleMe(w http.ResponseWriter, r *http.Request) {
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	now := s.nowFunc()
	user, sub, err := s.store.GetUserAndSubscription(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrAccountDeleted) {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Account not active.", 0)
			return
		}
		s.logger.Error("get user failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load account.", 0)
		return
	}
	if !s.isEmailAllowed(user.Email) {
		writeEmailNotAllowed(w)
		return
	}
	if s.selfHosted {
		sub = billing.SelfHostedSubscription(user.ID)
	}

	periodYM := now.UTC().Format("2006-01")
	usage, err := s.store.GetAIUsageMonthly(r.Context(), userID, periodYM)
	if err != nil {
		s.logger.Error("get ai usage failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load AI usage.", 0)
		return
	}

	syncMeta, err := s.store.GetSyncMeta(r.Context(), userID)
	if err != nil {
		s.logger.Error("get sync meta failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load sync status.", 0)
		return
	}

	limit := 0
	if !s.aiDisabled && billing.CanUseAI(sub, now) {
		limit = s.aiMonthlyQuota
	}

	httpx.WriteJSON(w, http.StatusOK, meResponse{
		User: meUser{
			ID:    user.ID.String(),
			Email: user.Email,
		},
		Subscription: meSubscription{
			Plan:              sub.PlanTier,
			Status:            sub.Status,
			CancelAtPeriodEnd: sub.CancelAtPeriodEnd,
			CurrentPeriodEnd:  unixPtr(sub.CurrentPeriodEnd),
			GraceUntil:        unixPtr(sub.GraceUntil),
		},
		AIUsage: meAIUsage{
			Period: periodYM,
			Used:   usage.RequestsCount,
			Limit:  limit,
		},
		Sync: meSync{
			LatestSeq:     syncMeta.LatestSeq,
			KeyVersion:    syncMeta.KeyVersion,
			SnapshotBytes: syncMeta.SnapshotBytes,
		},
	})
}

func (s *Service) isEmailAllowed(email string) bool {
	if len(s.allowedEmails) == 0 {
		return true
	}
	norm, err := normalizeEmail(email)
	if err != nil {
		norm = strings.ToLower(strings.TrimSpace(email))
	}
	_, ok := s.allowedEmails[norm]
	return ok
}

func writeEmailNotAllowed(w http.ResponseWriter) {
	httpx.WriteError(w, http.StatusForbidden, "email_not_allowed", "This email address is not authorized on this Mailien server.", 0)
}

func (s *Service) writeAuthStoreError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, store.ErrNotFound):
		httpx.WriteError(w, http.StatusUnauthorized, "invalid_challenge", "Invalid verification challenge.", 0)
	case errors.Is(err, store.ErrChallengeConsumed):
		httpx.WriteError(w, http.StatusUnauthorized, "challenge_consumed", "Verification challenge has already been used.", 0)
	case errors.Is(err, store.ErrChallengeExpired):
		httpx.WriteError(w, http.StatusUnauthorized, "challenge_expired", "Verification code has expired. Please request a new one.", 0)
	case errors.Is(err, store.ErrChallengeAttempts):
		httpx.WriteError(w, http.StatusTooManyRequests, "too_many_attempts", "Maximum verification attempts exceeded. Please request a new code.", 0)
	case errors.Is(err, store.ErrInvalidChallengeSecret):
		httpx.WriteError(w, http.StatusUnauthorized, "invalid_code", "Invalid verification code or token.", 0)
	case errors.Is(err, store.ErrAccountDeleted):
		httpx.WriteError(w, http.StatusForbidden, "account_deleted", "Account is deleted.", 0)
	default:
		s.logger.Error("verify auth challenge failed", "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Verification failed.", 0)
	}
}

func (s *Service) buildMagicLink(challengeID, rawToken string) string {
	u, err := url.Parse(s.webBaseURL + "/auth/verify")
	if err != nil {
		return s.webBaseURL + "/auth/verify?challenge_id=" + url.QueryEscape(challengeID) + "&token=" + url.QueryEscape(rawToken)
	}
	q := u.Query()
	q.Set("challenge_id", challengeID)
	q.Set("token", rawToken)
	u.RawQuery = q.Encode()
	return u.String()
}

func buildAuthSessionResponse(accessJWT, refreshPlain string, user store.User, sub store.Subscription) authSessionResponse {
	return authSessionResponse{
		AccessToken:  accessJWT,
		ExpiresInSec: int(AccessTokenTTL.Seconds()),
		RefreshToken: refreshPlain,
		User: authSessionUser{
			ID:               user.ID.String(),
			Email:            user.Email,
			Plan:             sub.PlanTier,
			Status:           sub.Status,
			CurrentPeriodEnd: unixPtr(sub.CurrentPeriodEnd),
			GraceUntil:       unixPtr(sub.GraceUntil),
		},
	}
}

func entitledUntilUnix(sub store.Subscription) int64 {
	if sub.Status == "past_due" && sub.GraceUntil != nil {
		return sub.GraceUntil.Unix()
	}
	if sub.CurrentPeriodEnd != nil {
		return sub.CurrentPeriodEnd.Unix()
	}
	return 0
}

func unixPtr(t *time.Time) *int64 {
	if t == nil || t.IsZero() {
		return nil
	}
	v := t.Unix()
	return &v
}

func normalizeEmail(raw string) (string, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || len(trimmed) > 254 || strings.ContainsAny(trimmed, "\r\n") {
		return "", errors.New("invalid email")
	}
	addr, err := mail.ParseAddress(trimmed)
	if err != nil || addr.Name != "" {
		return "", errors.New("invalid email format")
	}
	clean := strings.ToLower(strings.TrimSpace(addr.Address))
	local, domain, ok := strings.Cut(clean, "@")
	if !ok || local == "" || domain == "" || !strings.Contains(domain, ".") {
		return "", errors.New("invalid email domain")
	}
	if strings.HasPrefix(domain, ".") || strings.HasSuffix(domain, ".") {
		return "", errors.New("invalid email domain")
	}
	return clean, nil
}

func generate6DigitOTP() (string, error) {
	n, err := rand.Int(rand.Reader, big.NewInt(1_000_000))
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("%06d", n.Int64()), nil
}

func generateRandomToken(byteLen int) (string, error) {
	b := make([]byte, byteLen)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(b), nil
}

func generateRefreshToken() (string, error) {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	return "mlr_" + hex.EncodeToString(b), nil
}

func sha256Bytes(s string) []byte {
	sum := sha256.Sum256([]byte(s))
	return sum[:]
}

func truncateRunes(s string, maxRunes int) string {
	if utf8.RuneCountInString(s) <= maxRunes {
		return s
	}
	runes := []rune(s)
	return string(runes[:maxRunes])
}
