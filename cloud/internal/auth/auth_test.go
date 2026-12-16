package auth

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/json"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/lestrrat-go/jwx/v2/jwa"
	"github.com/lestrrat-go/jwx/v2/jwt"
	"github.com/rheckart/mailien/cloud/internal/store"
)

type sentChallenge struct {
	toEmail     string
	challengeID string
	code        string
	magicLink   string
}

type mockMailer struct {
	mu   sync.Mutex
	sent []sentChallenge
}

func (m *mockMailer) SendAuthChallenge(_ context.Context, toEmail, challengeID, code, magicLink string) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.sent = append(m.sent, sentChallenge{
		toEmail:     toEmail,
		challengeID: challengeID,
		code:        code,
		magicLink:   magicLink,
	})
	return nil
}

func (m *mockMailer) last() sentChallenge {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.sent[len(m.sent)-1]
}

func newTestAuthService(t *testing.T, clock *time.Time) (*Service, *store.MemoryStore, *mockMailer, *bytes.Buffer) {
	t.Helper()
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("GenerateKey: %v", err)
	}
	ms := store.NewMemoryStore()
	mm := &mockMailer{}
	var logBuf bytes.Buffer
	logger := slog.New(slog.NewJSONHandler(&logBuf, &slog.HandlerOptions{Level: slog.LevelDebug}))

	svc, err := NewService(Config{
		Store:          ms,
		Mailer:         mm,
		PrivateKey:     priv,
		Issuer:         "https://mailien-api.caballus.tech",
		WebBaseURL:     "https://mailien.caballus.tech",
		AIMonthlyQuota: 1500,
		Logger:         logger,
		NowFunc: func() time.Time {
			if clock != nil {
				return *clock
			}
			return time.Now().UTC()
		},
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}
	return svc, ms, mm, &logBuf
}

func TestAuthFlow_OTPAndRefreshReuseDetection(t *testing.T) {
	now := time.Date(2026, 12, 13, 14, 0, 0, 0, time.UTC)
	svc, _, mm, logBuf := newTestAuthService(t, &now)

	// 1. Start auth
	req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"Alice@Example.com"}`))
	req.RemoteAddr = "203.0.113.10:5555"
	rec := httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202, got %d: %s", rec.Code, rec.Body.String())
	}
	var startResp startResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &startResp); err != nil {
		t.Fatalf("decode startResp: %v", err)
	}
	if startResp.ChallengeID == "" || startResp.ExpiresInSec != 600 {
		t.Fatalf("unexpected startResp: %+v", startResp)
	}

	sent := mm.last()
	if len(sent.code) != 6 {
		t.Fatalf("expected 6-digit code, got %q", sent.code)
	}
	if !strings.HasPrefix(sent.magicLink, "https://mailien.caballus.tech/auth/verify?") {
		t.Fatalf("unexpected magic link: %q", sent.magicLink)
	}

	// 2. Verify with OTP
	deviceID := uuid.NewString()
	verifyBody := `{"challenge_id":"` + startResp.ChallengeID + `","code":"` + sent.code + `","device_id":"` + deviceID + `","device_name":"omarchy"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(verifyBody))
	rec = httptest.NewRecorder()
	svc.HandleVerify(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200, got %d: %s", rec.Code, rec.Body.String())
	}

	var sess authSessionResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &sess); err != nil {
		t.Fatalf("decode verify: %v", err)
	}
	if sess.AccessToken == "" || sess.ExpiresInSec != 900 || !strings.HasPrefix(sess.RefreshToken, "mlr_") {
		t.Fatalf("unexpected session tokens: %+v", sess)
	}
	if sess.User.Email != "alice@example.com" || sess.User.Plan != "free" || sess.User.Status != "inactive" {
		t.Fatalf("unexpected user payload: %+v", sess.User)
	}

	// Verify JWT works via RequireAuth and HandleMe
	uid, err := svc.VerifyAccessToken(sess.AccessToken)
	if err != nil || uid.String() != sess.User.ID {
		t.Fatalf("VerifyAccessToken failed: uid=%v err=%v", uid, err)
	}

	var meCalled bool
	meHandler := svc.RequireAuth(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		meCalled = true
		svc.HandleMe(w, r)
	}))
	req = httptest.NewRequest(http.MethodGet, "/v1/auth/me", nil)
	req.Header.Set("Authorization", "Bearer "+sess.AccessToken)
	rec = httptest.NewRecorder()
	meHandler.ServeHTTP(rec, req)
	if !meCalled || rec.Code != http.StatusOK {
		t.Fatalf("GET /v1/auth/me failed: code=%d body=%s", rec.Code, rec.Body.String())
	}

	// 3. Reusing already consumed challenge fails
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(verifyBody))
	rec = httptest.NewRecorder()
	svc.HandleVerify(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 on consumed challenge, got %d", rec.Code)
	}

	// 4. Refresh rotates token
	refreshBody := `{"refresh_token":"` + sess.RefreshToken + `","device_id":"` + deviceID + `"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/refresh", strings.NewReader(refreshBody))
	rec = httptest.NewRecorder()
	svc.HandleRefresh(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 on refresh, got %d: %s", rec.Code, rec.Body.String())
	}
	var rotated authSessionResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &rotated); err != nil {
		t.Fatalf("decode refresh: %v", err)
	}
	if rotated.RefreshToken == sess.RefreshToken || !strings.HasPrefix(rotated.RefreshToken, "mlr_") {
		t.Fatal("expected rotated refresh token")
	}

	// 5. Reusing old refresh token triggers 401 token_reused AND revokes family
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/refresh", strings.NewReader(refreshBody))
	rec = httptest.NewRecorder()
	svc.HandleRefresh(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 token_reused, got %d", rec.Code)
	}
	if !strings.Contains(rec.Body.String(), `"token_reused"`) {
		t.Fatalf("expected token_reused error code, got %s", rec.Body.String())
	}

	// Subsequent refresh with rotated token must also fail because entire family was revoked
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/refresh", strings.NewReader(`{"refresh_token":"`+rotated.RefreshToken+`","device_id":"`+deviceID+`"}`))
	rec = httptest.NewRecorder()
	svc.HandleRefresh(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 after family revocation, got %d", rec.Code)
	}

	// Ensure OTP/token secrets never leaked into logs
	logs := logBuf.String()
	if strings.Contains(logs, sent.code) || strings.Contains(logs, sess.RefreshToken) {
		t.Fatal("sensitive auth secret found in logs")
	}
}

func TestAuth_MagicLinkVerifyAndMaxAttempts(t *testing.T) {
	now := time.Date(2026, 12, 13, 14, 0, 0, 0, time.UTC)
	svc, _, mm, _ := newTestAuthService(t, &now)

	// Start challenge 1: test 5 failed guesses lock out the 6th
	req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"lockout@example.com"}`))
	req.RemoteAddr = "198.51.100.5:1234"
	rec := httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202, got %d", rec.Code)
	}
	ch1 := mm.last()
	devID := uuid.NewString()
	wrongCode := "000000"
	if ch1.code == wrongCode {
		wrongCode = "999999"
	}
	for i := 0; i < 5; i++ {
		r := httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+ch1.challengeID+`","code":"`+wrongCode+`","device_id":"`+devID+`"}`))
		w := httptest.NewRecorder()
		svc.HandleVerify(w, r)
		if w.Code != http.StatusUnauthorized {
			t.Fatalf("attempt %d: expected 401, got %d", i+1, w.Code)
		}
	}
	// 6th attempt even with correct code must be rejected with 429
	r := httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+ch1.challengeID+`","code":"`+ch1.code+`","device_id":"`+devID+`"}`))
	w := httptest.NewRecorder()
	svc.HandleVerify(w, r)
	if w.Code != http.StatusTooManyRequests {
		t.Fatalf("expected 429 on 6th attempt, got %d: %s", w.Code, w.Body.String())
	}

	// Start challenge 2: verify via magic link token
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"magic@example.com"}`))
	req.RemoteAddr = "198.51.100.6:1234"
	rec = httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202, got %d", rec.Code)
	}
	ch2 := mm.last()
	u, err := url.Parse(ch2.magicLink)
	if err != nil {
		t.Fatalf("parse magic link: %v", err)
	}
	tok := u.Query().Get("token")
	cid := u.Query().Get("challenge_id")
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+cid+`","token":"`+tok+`","device_id":"`+devID+`"}`))
	rec = httptest.NewRecorder()
	svc.HandleVerify(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("magic link verify expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
}

func TestAuth_RateLimitPerIPAndEmail(t *testing.T) {
	now := time.Date(2026, 12, 13, 14, 0, 0, 0, time.UTC)
	svc, _, _, _ := newTestAuthService(t, &now)

	// 5 requests from same IP for different emails succeed, 6th returns 429
	for i := 0; i < 5; i++ {
		body := `{"email":"u` + string(rune('a'+i)) + `@example.com"}`
		req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(body))
		req.RemoteAddr = "192.0.2.99:4000"
		rec := httptest.NewRecorder()
		svc.HandleStart(rec, req)
		if rec.Code != http.StatusAccepted {
			t.Fatalf("req %d expected 202, got %d", i+1, rec.Code)
		}
	}
	req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"sixth@example.com"}`))
	req.RemoteAddr = "192.0.2.99:4001"
	rec := httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusTooManyRequests {
		t.Fatalf("expected 429 on 6th IP request, got %d", rec.Code)
	}
	if rec.Header().Get("Retry-After") == "" {
		t.Fatal("expected Retry-After header on 429")
	}

	// Same email from 6 different IPs also gets rate-limited on 6th
	for i := 0; i < 5; i++ {
		req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"victim@example.com"}`))
		req.RemoteAddr = "198.51.100." + string(rune('1'+i)) + ":1000"
		rec := httptest.NewRecorder()
		svc.HandleStart(rec, req)
		if rec.Code != http.StatusAccepted {
			t.Fatalf("email req %d expected 202, got %d", i+1, rec.Code)
		}
	}
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"victim@example.com"}`))
	req.RemoteAddr = "198.51.100.90:1000"
	rec = httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusTooManyRequests {
		t.Fatalf("expected 429 on 6th email request, got %d", rec.Code)
	}
}

func TestAuth_SelfHostedAllowlistPlanAndAIDisabled(t *testing.T) {
	now := time.Date(2026, 12, 16, 14, 0, 0, 0, time.UTC)
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("GenerateKey: %v", err)
	}
	pub := priv.Public().(ed25519.PublicKey)
	ms := store.NewMemoryStore()
	mm := &mockMailer{}

	svc, err := NewService(Config{
		Store:          ms,
		Mailer:         mm,
		PrivateKey:     priv,
		Issuer:         "http://localhost:8080",
		WebBaseURL:     "http://localhost:8080",
		AIMonthlyQuota: 100000,
		SelfHosted:     true,
		AllowedEmails:  []string{"Alice@Example.com"},
		AIDisabled:     true,
		NowFunc:        func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	// 1. Disallowed email rejected with 403 email_not_allowed before mailer or rate limiter.
	req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"intruder@example.com"}`))
	req.RemoteAddr = "127.0.0.1:4000"
	rec := httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusForbidden || !strings.Contains(rec.Body.String(), `"email_not_allowed"`) {
		t.Fatalf("expected 403 email_not_allowed, got %d: %s", rec.Code, rec.Body.String())
	}
	mm.mu.Lock()
	sentCount := len(mm.sent)
	mm.mu.Unlock()
	if sentCount != 0 {
		t.Fatalf("expected mailer not to be called for disallowed email, got %d calls", sentCount)
	}

	// 2. Allowed email (case-insensitive) succeeds.
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"ALICE@example.com"}`))
	req.RemoteAddr = "127.0.0.1:4001"
	rec = httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202 for allowed email, got %d: %s", rec.Code, rec.Body.String())
	}
	ch := mm.last()

	// 3. Verify returns plan=self_hosted, status=active in JSON and JWT claims.
	devID := uuid.NewString()
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+ch.challengeID+`","code":"`+ch.code+`","device_id":"`+devID+`"}`))
	rec = httptest.NewRecorder()
	svc.HandleVerify(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 verify, got %d: %s", rec.Code, rec.Body.String())
	}
	var sess authSessionResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &sess)
	if sess.User.Plan != "self_hosted" || sess.User.Status != "active" {
		t.Fatalf("expected plan=self_hosted status=active, got %+v", sess.User)
	}

	tok, err := jwt.Parse([]byte(sess.AccessToken), jwt.WithKey(jwa.EdDSA, pub), jwt.WithClock(jwt.ClockFunc(func() time.Time { return now })))
	if err != nil {
		t.Fatalf("parse JWT: %v", err)
	}
	if plan, _ := tok.Get("plan"); plan != "self_hosted" {
		t.Fatalf("expected JWT plan=self_hosted, got %v", plan)
	}
	if status, _ := tok.Get("status"); status != "active" {
		t.Fatalf("expected JWT status=active, got %v", status)
	}

	// 4. /v1/auth/me reports self_hosted/active and ai_usage.limit=0 when AIDisabled=true.
	meHandler := svc.RequireAuth(http.HandlerFunc(svc.HandleMe))
	req = httptest.NewRequest(http.MethodGet, "/v1/auth/me", nil)
	req.Header.Set("Authorization", "Bearer "+sess.AccessToken)
	rec = httptest.NewRecorder()
	meHandler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 /v1/auth/me, got %d: %s", rec.Code, rec.Body.String())
	}
	var me meResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &me)
	if me.Subscription.Plan != "self_hosted" || me.Subscription.Status != "active" || me.AIUsage.Limit != 0 {
		t.Fatalf("unexpected /v1/auth/me response: %+v", me)
	}

	// 5. Refresh maintains self_hosted/active.
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/refresh", strings.NewReader(`{"refresh_token":"`+sess.RefreshToken+`","device_id":"`+devID+`"}`))
	rec = httptest.NewRecorder()
	svc.HandleRefresh(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 refresh, got %d: %s", rec.Code, rec.Body.String())
	}
	var rotated authSessionResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &rotated)
	if rotated.User.Plan != "self_hosted" || rotated.User.Status != "active" {
		t.Fatalf("unexpected rotated user: %+v", rotated.User)
	}

	// 6. Removing user from allowlist blocks HandleMe, HandleRefresh, and pending HandleVerify.
	req = httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"alice@example.com"}`))
	req.RemoteAddr = "127.0.0.1:4002"
	rec = httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202 for pending challenge start, got %d", rec.Code)
	}
	pendingCh := mm.last()

	restrictedSvc, err := NewService(Config{
		Store:          ms,
		Mailer:         mm,
		PrivateKey:     priv,
		Issuer:         "http://localhost:8080",
		WebBaseURL:     "http://localhost:8080",
		AIMonthlyQuota: 100000,
		SelfHosted:     true,
		AllowedEmails:  []string{"other@example.com"},
		NowFunc:        func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService restricted: %v", err)
	}

	restrictedMe := restrictedSvc.RequireAuth(http.HandlerFunc(restrictedSvc.HandleMe))
	req = httptest.NewRequest(http.MethodGet, "/v1/auth/me", nil)
	req.Header.Set("Authorization", "Bearer "+rotated.AccessToken)
	rec = httptest.NewRecorder()
	restrictedMe.ServeHTTP(rec, req)
	if rec.Code != http.StatusForbidden || !strings.Contains(rec.Body.String(), `"email_not_allowed"`) {
		t.Fatalf("expected 403 email_not_allowed on HandleMe after removal, got %d: %s", rec.Code, rec.Body.String())
	}

	req = httptest.NewRequest(http.MethodPost, "/v1/auth/refresh", strings.NewReader(`{"refresh_token":"`+rotated.RefreshToken+`","device_id":"`+devID+`"}`))
	rec = httptest.NewRecorder()
	restrictedSvc.HandleRefresh(rec, req)
	if rec.Code != http.StatusForbidden || !strings.Contains(rec.Body.String(), `"email_not_allowed"`) {
		t.Fatalf("expected 403 email_not_allowed on HandleRefresh after removal, got %d: %s", rec.Code, rec.Body.String())
	}

	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+pendingCh.challengeID+`","code":"`+pendingCh.code+`","device_id":"`+devID+`"}`))
	rec = httptest.NewRecorder()
	restrictedSvc.HandleVerify(rec, req)
	if rec.Code != http.StatusForbidden || !strings.Contains(rec.Body.String(), `"email_not_allowed"`) {
		t.Fatalf("expected 403 email_not_allowed on HandleVerify after removal, got %d: %s", rec.Code, rec.Body.String())
	}
}

func TestAuth_SelfHostedOpenRegistrationWithAIEnabled(t *testing.T) {
	now := time.Date(2026, 12, 16, 14, 0, 0, 0, time.UTC)
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	ms := store.NewMemoryStore()
	mm := &mockMailer{}

	svc, err := NewService(Config{
		Store:          ms,
		Mailer:         mm,
		PrivateKey:     priv,
		Issuer:         "http://localhost:8080",
		WebBaseURL:     "http://localhost:8080",
		AIMonthlyQuota: 100000,
		SelfHosted:     true,
		AIDisabled:     false,
		NowFunc:        func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	req := httptest.NewRequest(http.MethodPost, "/v1/auth/start", strings.NewReader(`{"email":"anyone@example.com"}`))
	req.RemoteAddr = "127.0.0.1:4010"
	rec := httptest.NewRecorder()
	svc.HandleStart(rec, req)
	if rec.Code != http.StatusAccepted {
		t.Fatalf("expected 202 with open registration, got %d: %s", rec.Code, rec.Body.String())
	}
	ch := mm.last()

	req = httptest.NewRequest(http.MethodPost, "/v1/auth/verify", strings.NewReader(`{"challenge_id":"`+ch.challengeID+`","code":"`+ch.code+`","device_id":"`+uuid.NewString()+`"}`))
	rec = httptest.NewRecorder()
	svc.HandleVerify(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 verify, got %d: %s", rec.Code, rec.Body.String())
	}
	var sess authSessionResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &sess)

	meHandler := svc.RequireAuth(http.HandlerFunc(svc.HandleMe))
	req = httptest.NewRequest(http.MethodGet, "/v1/auth/me", nil)
	req.Header.Set("Authorization", "Bearer "+sess.AccessToken)
	rec = httptest.NewRecorder()
	meHandler.ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 /v1/auth/me, got %d: %s", rec.Code, rec.Body.String())
	}
	var me meResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &me)
	if me.Subscription.Plan != "self_hosted" || me.AIUsage.Limit != 100000 {
		t.Fatalf("expected limit=100000 when AI enabled, got %+v", me)
	}
}
