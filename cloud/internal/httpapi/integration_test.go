package httpapi

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/rheckart/mailien/cloud/internal/ai"
	"github.com/rheckart/mailien/cloud/internal/auth"
	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/config"
	"github.com/rheckart/mailien/cloud/internal/mailer"
	"github.com/rheckart/mailien/cloud/internal/store"
	syncsvc "github.com/rheckart/mailien/cloud/internal/sync"
	"github.com/stripe/stripe-go/v87"
	"github.com/stripe/stripe-go/v87/webhook"
)

type testMailer struct {
	mu   sync.Mutex
	code string
	link string
}

func (m *testMailer) SendAuthChallenge(_ context.Context, _, _, code, magicLink string) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.code = code
	m.link = magicLink
	return nil
}

type testStripeGateway struct{}

func (g *testStripeGateway) CreateCustomer(_ context.Context, _ string, _ uuid.UUID) (string, error) {
	return "cus_pg_test_" + uuid.NewString()[:8], nil
}
func (g *testStripeGateway) CreateCheckoutSession(_ context.Context, _ *stripe.CheckoutSessionParams) (string, error) {
	return "https://checkout.stripe.com/c/pay/cs_pg_test", nil
}
func (g *testStripeGateway) CreatePortalSession(_ context.Context, _ *stripe.BillingPortalSessionParams) (string, error) {
	return "https://billing.stripe.com/p/session/bps_pg_test", nil
}

func TestRouter_HealthAndErrorEnvelopes(t *testing.T) {
	ms := store.NewMemoryStore()
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	var logBuf bytes.Buffer
	logger := slog.New(slog.NewJSONHandler(&logBuf, nil))

	authSvc, _ := auth.NewService(auth.Config{
		Store: ms, Mailer: &testMailer{}, PrivateKey: priv, WebBaseURL: "https://mailien.caballus.tech", AIMonthlyQuota: 1500, Logger: logger,
	})
	billingSvc, _ := billing.NewService(billing.Config{
		Store: ms, Gateway: &testStripeGateway{}, WebhookSecret: "whsec_x", PriceProMonthly: "pm", PriceProAnnual: "pa", PortalConfigID: "bpc_1", WebBaseURL: "https://mailien.caballus.tech", Logger: logger,
	})
	aiSvc, _ := ai.NewService(ai.Config{
		Store: ms, GeminiAPIKey: "g", GeminiModel: "gemini-2.5-flash", GeminiBaseURL: "http://127.0.0.1:1", OpenRouterAPIKey: "o", OpenRouterModel: "google/gemini-2.5-flash", OpenRouterBaseURL: "http://127.0.0.1:1", MonthlyQuota: 1500, Logger: logger,
	})
	syncSvc, _ := syncsvc.NewService(syncsvc.Config{Store: ms, Logger: logger})

	router := NewRouter(Dependencies{
		Store: ms, Auth: authSvc, Billing: billingSvc, AI: aiSvc, Sync: syncSvc, Logger: logger,
	})

	// /healthz
	rec := httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"ok":true`) {
		t.Fatalf("/healthz failed: %d %s", rec.Code, rec.Body.String())
	}

	// /readyz
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/readyz", nil))
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"db":"up"`) {
		t.Fatalf("/readyz failed: %d %s", rec.Code, rec.Body.String())
	}

	// 404 JSON envelope
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/v1/does-not-exist", nil))
	if rec.Code != http.StatusNotFound || !strings.Contains(rec.Body.String(), `"code":"not_found"`) {
		t.Fatalf("expected 404 JSON envelope, got %d %s", rec.Code, rec.Body.String())
	}

	// 405 JSON envelope
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodDelete, "/healthz", nil))
	if rec.Code != http.StatusMethodNotAllowed || !strings.Contains(rec.Body.String(), `"code":"method_not_allowed"`) {
		t.Fatalf("expected 405 JSON envelope, got %d %s", rec.Code, rec.Body.String())
	}

	// Unauthenticated request returns 401 JSON envelope
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/v1/auth/me", nil))
	if rec.Code != http.StatusUnauthorized || !strings.Contains(rec.Body.String(), `"code":"unauthorized"`) {
		t.Fatalf("expected 401 JSON envelope, got %d %s", rec.Code, rec.Body.String())
	}
}

func TestPostgres16Integration(t *testing.T) {
	dsn := os.Getenv("TEST_DATABASE_URL")
	if dsn == "" {
		t.Skip("TEST_DATABASE_URL not set; skipping real Postgres 16 integration suite")
	}

	ctx := context.Background()
	pool, err := pgxpool.New(ctx, dsn)
	if err != nil {
		t.Fatalf("pgxpool.New: %v", err)
	}
	defer pool.Close()

	st := store.NewPostgresStore(pool)
	if err := st.Ping(ctx); err != nil {
		t.Fatalf("Ping: %v", err)
	}

	// Run idempotent migrations twice
	if err := st.Migrate(ctx); err != nil {
		t.Fatalf("Migrate #1: %v", err)
	}
	if err := st.Migrate(ctx); err != nil {
		t.Fatalf("Migrate #2 (idempotent): %v", err)
	}

	// Verify all 9 Section 4.2 tables exist
	for _, tbl := range []string{
		"users", "auth_challenges", "refresh_tokens", "subscriptions",
		"stripe_events", "sync_snapshots", "sync_deltas", "ai_usage_monthly", "ai_verdict_cache",
	} {
		var exists bool
		err := pool.QueryRow(ctx, `
			SELECT EXISTS (
				SELECT 1 FROM information_schema.tables
				WHERE table_schema = 'public' AND table_name = $1
			)
		`, tbl).Scan(&exists)
		if err != nil || !exists {
			t.Fatalf("expected table %s to exist (exists=%v err=%v)", tbl, exists, err)
		}
	}

	// Mock Gemini AI upstream
	geminiCalls := 0
	geminiSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		geminiCalls++
		_ = json.NewEncoder(w).Encode(map[string]any{
			"candidates": []map[string]any{{
				"content": map[string]any{
					"parts": []map[string]string{{
						"text": `{"verdict":"likely_scam","confidence":0.97,"red_flags":["Gift card scam"],"summary":"Phishing attempt."}`,
					}},
				},
			}},
			"usageMetadata": map[string]int{"promptTokenCount": 500, "candidatesTokenCount": 100},
		})
	}))
	defer geminiSrv.Close()

	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	tm := &testMailer{}
	var logBuf bytes.Buffer
	var logMu sync.Mutex
	logger := slog.New(slog.NewJSONHandler(&syncWriter{mu: &logMu, buf: &logBuf}, &slog.HandlerOptions{Level: slog.LevelInfo}))
	t.Cleanup(func() {
		if t.Failed() {
			logMu.Lock()
			t.Logf("server logs:\n%s", logBuf.String())
			logMu.Unlock()
		}
	})
	whSecret := "whsec_pg16_integration"

	authSvc, err := auth.NewService(auth.Config{
		Store:          st,
		Mailer:         tm,
		PrivateKey:     priv,
		Issuer:         "https://mailien-api.caballus.tech",
		WebBaseURL:     "https://mailien.caballus.tech",
		AIMonthlyQuota: 2,
		Logger:         logger,
	})
	if err != nil {
		t.Fatalf("authSvc: %v", err)
	}
	billingSvc, err := billing.NewService(billing.Config{
		Store:           st,
		Gateway:         &testStripeGateway{},
		WebhookSecret:   whSecret,
		PriceProMonthly: "price_pg_monthly",
		PriceProAnnual:  "price_pg_annual",
		PortalConfigID:  "bpc_pg_test",
		WebBaseURL:      "https://mailien.caballus.tech",
		Logger:          logger,
	})
	if err != nil {
		t.Fatalf("billingSvc: %v", err)
	}
	aiSvc, err := ai.NewService(ai.Config{
		Store:             st,
		GeminiAPIKey:      "gem-pg-key",
		GeminiModel:       "gemini-2.5-flash",
		GeminiBaseURL:     geminiSrv.URL,
		OpenRouterAPIKey:  "or-pg-key",
		OpenRouterModel:   "google/gemini-2.5-flash",
		OpenRouterBaseURL: geminiSrv.URL,
		MonthlyQuota:      2,
		Logger:            logger,
	})
	if err != nil {
		t.Fatalf("aiSvc: %v", err)
	}
	syncSvc, err := syncsvc.NewService(syncsvc.Config{Store: st, Logger: logger})
	if err != nil {
		t.Fatalf("syncSvc: %v", err)
	}

	router := NewRouter(Dependencies{
		Store: st, Auth: authSvc, Billing: billingSvc, AI: aiSvc, Sync: syncSvc, Logger: logger,
	})
	srv := httptest.NewServer(router)
	defer srv.Close()

	// 1. Health & Readyz
	resp, err := http.Get(srv.URL + "/readyz")
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("/readyz failed: status=%v err=%v", resp, err)
	}
	resp.Body.Close()

	// 2. Auth start -> verify -> refresh -> reuse
	startResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/start", "", `{"email":"pguser@example.com"}`, http.StatusAccepted)
	var startData struct {
		ChallengeID string `json:"challenge_id"`
	}
	_ = json.Unmarshal(startResp, &startData)

	devID := uuid.NewString()
	verifyResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/verify", "",
		`{"challenge_id":"`+startData.ChallengeID+`","code":"`+tm.code+`","device_id":"`+devID+`","device_name":"pg-test"}`,
		http.StatusOK,
	)
	var sess struct {
		AccessToken  string `json:"access_token"`
		RefreshToken string `json:"refresh_token"`
		User         struct {
			ID string `json:"id"`
		} `json:"user"`
	}
	_ = json.Unmarshal(verifyResp, &sess)

	// Refresh rotation & reuse detection
	rotResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/refresh", "",
		`{"refresh_token":"`+sess.RefreshToken+`","device_id":"`+devID+`"}`, http.StatusOK,
	)
	var rotSess struct {
		AccessToken  string `json:"access_token"`
		RefreshToken string `json:"refresh_token"`
	}
	_ = json.Unmarshal(rotResp, &rotSess)

	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/refresh", "",
		`{"refresh_token":"`+sess.RefreshToken+`","device_id":"`+devID+`"}`, http.StatusUnauthorized,
	)
	// New token in revoked family must also fail
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/refresh", "",
		`{"refresh_token":"`+rotSess.RefreshToken+`","device_id":"`+devID+`"}`, http.StatusUnauthorized,
	)

	// 3. Billing checkout + shared Stripe app filter + idempotency + past_due grace
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/billing/checkout", sess.AccessToken, `{"plan":"pro_monthly"}`, http.StatusOK)

	var custID string
	_ = pool.QueryRow(ctx, `SELECT stripe_customer_id FROM users WHERE id = $1`, sess.User.ID).Scan(&custID)
	if custID == "" {
		t.Fatal("expected stripe_customer_id saved in Postgres")
	}

	// Unrelated Stripe product must be ignored with zero DB writes
	unrelatedEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_unrelated_pg_1",
		"type":        "invoice.paid",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "in_unrelated",
				"customer": "cus_unrelated",
				"metadata": map[string]string{"app": "other_site"},
				"lines": map[string]any{
					"data": []map[string]any{{
						"pricing": map[string]any{
							"type":          "price_details",
							"price_details": map[string]any{"price": "price_other"},
						},
					}},
				},
			},
		},
	})
	whBody := doSignedWebhookHTTP(t, srv.URL+"/v1/webhooks/stripe", whSecret, unrelatedEvt, http.StatusOK)
	if !strings.Contains(string(whBody), `"ignored":true`) {
		t.Fatalf("expected ignored:true, got %s", string(whBody))
	}
	var evCount int
	_ = pool.QueryRow(ctx, `SELECT COUNT(*) FROM stripe_events WHERE event_id = 'evt_unrelated_pg_1'`).Scan(&evCount)
	if evCount != 0 {
		t.Fatalf("expected 0 stripe_events rows for unrelated event, got %d", evCount)
	}

	// Checkout completed + duplicate idempotency
	csEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_pg_cs_1",
		"type":        "checkout.session.completed",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":           "cs_pg_1",
				"customer":     custID,
				"subscription": "sub_pg_1",
				"metadata":     map[string]string{"app": "mailien", "user_id": sess.User.ID},
			},
		},
	})
	doSignedWebhookHTTP(t, srv.URL+"/v1/webhooks/stripe", whSecret, csEvt, http.StatusOK)
	doSignedWebhookHTTP(t, srv.URL+"/v1/webhooks/stripe", whSecret, csEvt, http.StatusOK)

	_ = pool.QueryRow(ctx, `SELECT COUNT(*) FROM stripe_events WHERE event_id = 'evt_pg_cs_1'`).Scan(&evCount)
	if evCount != 1 {
		t.Fatalf("expected 1 stripe_events row after duplicate delivery, got %d", evCount)
	}

	// invoice.payment_failed -> verify grace_until is ~7 days ahead in Postgres
	failEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_pg_fail_1",
		"type":        "invoice.payment_failed",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "in_pg_fail_1",
				"customer": custID,
				"parent": map[string]any{
					"type": "subscription_details",
					"subscription_details": map[string]any{
						"subscription": "sub_pg_1",
						"metadata":     map[string]string{"app": "mailien", "user_id": sess.User.ID},
					},
				},
			},
		},
	})
	doSignedWebhookHTTP(t, srv.URL+"/v1/webhooks/stripe", whSecret, failEvt, http.StatusOK)
	var graceUntil time.Time
	var subStatus string
	_ = pool.QueryRow(ctx, `SELECT status, grace_until FROM subscriptions WHERE user_id = $1`, sess.User.ID).Scan(&subStatus, &graceUntil)
	if subStatus != "past_due" || time.Until(graceUntil) < 6*24*time.Hour {
		t.Fatalf("expected past_due with ~7d grace_until, got status=%s grace=%v", subStatus, graceUntil)
	}

	// invoice.paid restores active
	paidEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_pg_paid_1",
		"type":        "invoice.paid",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "in_pg_paid_1",
				"customer": custID,
				"parent": map[string]any{
					"type": "subscription_details",
					"subscription_details": map[string]any{
						"subscription": "sub_pg_1",
					},
				},
				"lines": map[string]any{
					"data": []map[string]any{{
						"pricing": map[string]any{
							"type":          "price_details",
							"price_details": map[string]any{"price": "price_pg_monthly"},
						},
					}},
				},
			},
		},
	})
	doSignedWebhookHTTP(t, srv.URL+"/v1/webhooks/stripe", whSecret, paidEvt, http.StatusOK)

	// 4. Sync snapshot/delta/concurrency/compaction against real Postgres 16
	nonce := base64.StdEncoding.EncodeToString(make([]byte, 24))
	salt := base64.StdEncoding.EncodeToString(make([]byte, 16))
	cipher := base64.StdEncoding.EncodeToString([]byte("encrypted-sync-payload-1234567890"))

	snapBody, _ := json.Marshal(map[string]any{
		"kind": "snapshot", "base_seq": 0, "schema_version": 1, "key_version": 1,
		"kdf_salt_b64": salt, "alg": "xchacha20-poly1305", "nonce_b64": nonce, "ciphertext_b64": cipher,
	})
	snapResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/sync", sess.AccessToken, string(snapBody), http.StatusOK)
	var pushOut struct {
		NewSeq          int64 `json:"new_seq"`
		NeedsCompaction bool  `json:"needs_compaction"`
	}
	_ = json.Unmarshal(snapResp, &pushOut)
	seq := pushOut.NewSeq

	// Concurrent race: 8 parallel goroutines try pushing delta with same base_seq=seq
	var wg sync.WaitGroup
	var okCount, conflictCount int
	var mu sync.Mutex
	var winningSeq int64
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			dBody, _ := json.Marshal(map[string]any{
				"kind": "delta", "base_seq": seq, "schema_version": 1, "key_version": 1,
				"alg": "xchacha20-poly1305", "nonce_b64": nonce, "ciphertext_b64": cipher,
			})
			req, _ := http.NewRequest(http.MethodPost, srv.URL+"/v1/sync", strings.NewReader(string(dBody)))
			req.Header.Set("Authorization", "Bearer "+sess.AccessToken)
			req.Header.Set("X-Device-Id", devID)
			req.Header.Set("Content-Type", "application/json")
			r, err := http.DefaultClient.Do(req)
			if err != nil {
				t.Errorf("concurrent push failed: %v", err)
				return
			}
			defer r.Body.Close()
			mu.Lock()
			defer mu.Unlock()
			switch r.StatusCode {
			case http.StatusOK:
				okCount++
				var res struct {
					NewSeq int64 `json:"new_seq"`
				}
				_ = json.NewDecoder(r.Body).Decode(&res)
				winningSeq = res.NewSeq
			case http.StatusConflict:
				conflictCount++
			default:
				t.Errorf("unexpected concurrent status %d", r.StatusCode)
			}
		}()
	}
	wg.Wait()
	if okCount != 1 || conflictCount != 7 || winningSeq <= seq {
		t.Fatalf("expected 1 winner + 7 conflicts, got ok=%d conflict=%d winningSeq=%d", okCount, conflictCount, winningSeq)
	}
	seq = winningSeq

	// Push 50 more deltas so total uncompacted deltas == 51 -> needs_compaction: true
	for i := 0; i < 50; i++ {
		dBody, _ := json.Marshal(map[string]any{
			"kind": "delta", "base_seq": seq, "schema_version": 1, "key_version": 1,
			"alg": "xchacha20-poly1305", "nonce_b64": nonce, "ciphertext_b64": cipher,
		})
		res := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/sync", sess.AccessToken, string(dBody), http.StatusOK)
		_ = json.Unmarshal(res, &pushOut)
		seq = pushOut.NewSeq
	}
	if !pushOut.NeedsCompaction {
		t.Fatal("expected needs_compaction=true in Postgres after 51 deltas")
	}

	// Push compacted snapshot at base_seq=seq -> nextval allocates strictly higher seq & prunes deltas
	snapBody2, _ := json.Marshal(map[string]any{
		"kind": "snapshot", "base_seq": seq, "schema_version": 1, "key_version": 1,
		"kdf_salt_b64": salt, "alg": "xchacha20-poly1305", "nonce_b64": nonce, "ciphertext_b64": cipher,
	})
	snapResp2 := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/sync", sess.AccessToken, string(snapBody2), http.StatusOK)
	_ = json.Unmarshal(snapResp2, &pushOut)
	if pushOut.NewSeq <= seq || pushOut.NeedsCompaction {
		t.Fatalf("expected strictly monotonic snapshot seq > %d, got %+v", seq, pushOut)
	}
	var remainingDeltas int
	_ = pool.QueryRow(ctx, `SELECT COUNT(*) FROM sync_deltas WHERE user_id = $1`, sess.User.ID).Scan(&remainingDeltas)
	if remainingDeltas != 0 {
		t.Fatalf("expected 0 uncompacted deltas after snapshot compaction, got %d", remainingDeltas)
	}
	// Lagging client at since_seq=2 with include_snapshot=false must still receive snapshot when snapshot.seq > since_seq
	laggingGet := mustDoJSON(t, http.MethodGet, srv.URL+"/v1/sync?since_seq=2&include_snapshot=false", sess.AccessToken, "", http.StatusOK)
	var lagState struct {
		LatestSeq int64           `json:"latest_seq"`
		Snapshot  json.RawMessage `json:"snapshot"`
	}
	_ = json.Unmarshal(laggingGet, &lagState)
	if lagState.LatestSeq != pushOut.NewSeq || string(lagState.Snapshot) == "null" || len(lagState.Snapshot) == 0 {
		t.Fatalf("expected snapshot returned for lagging client after compaction, got %s", string(laggingGet))
	}

	// 5. AI Scam Check cache + quota against real Postgres
	aiBody := `{"message_fingerprint":"sha256:pgtest1","context":{"subject":"TOP_SECRET_PG_SUBJ","body_text":"TOP_SECRET_PG_BODY"}}`
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/ai/scam-check", sess.AccessToken, aiBody, http.StatusOK)
	aiCached := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/ai/scam-check", sess.AccessToken, aiBody, http.StatusOK)
	if !strings.Contains(string(aiCached), `"cached":true`) || geminiCalls != 1 {
		t.Fatalf("expected cached:true and 1 gemini call, got %s (calls=%d)", string(aiCached), geminiCalls)
	}
	// force_fresh=true uses quota #2
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/ai/scam-check", sess.AccessToken,
		`{"message_fingerprint":"sha256:pgtest1","force_fresh":true,"context":{"body_text":"hi"}}`, http.StatusOK,
	)
	// Quota #3 exceeds limit=2 -> 429
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/ai/scam-check", sess.AccessToken,
		`{"message_fingerprint":"sha256:pgtest2","context":{"body_text":"hi"}}`, http.StatusTooManyRequests,
	)

	// Zero email body/subject in logs
	logMu.Lock()
	logContents := logBuf.String()
	logMu.Unlock()
	if strings.Contains(logContents, "TOP_SECRET_PG_") {
		t.Fatalf("email content leaked to Postgres integration logs")
	}

	// 6. Maintenance cleanup job test
	now := time.Now().UTC()
	_, _ = pool.Exec(ctx, `INSERT INTO auth_challenges (email, code_hash, token_hash, expires_at) VALUES ('old@example.com', '\x01', '\x02', $1)`, now.Add(-48*time.Hour))
	_, _ = pool.Exec(ctx, `INSERT INTO auth_challenges (email, code_hash, token_hash, expires_at) VALUES ('fresh@example.com', '\x03', '\x04', $1)`, now.Add(10*time.Minute))
	_, _ = pool.Exec(ctx, `INSERT INTO ai_verdict_cache (user_id, message_fingerprint, verdict_json, expires_at) VALUES ($1, 'expired_fp', '{}'::jsonb, $2)`, sess.User.ID, now.Add(-time.Hour))
	_, _ = pool.Exec(ctx, `INSERT INTO stripe_events (event_id, event_type, processed_at) VALUES ('evt_old_95d', 'invoice.paid', $1)`, now.Add(-95*24*time.Hour))

	chDel, cacheDel, err := st.PurgeExpiredChallengesAndCache(ctx, now)
	if err != nil || chDel < 1 || cacheDel < 1 {
		t.Fatalf("expected expired challenges & cache purged, got ch=%d cache=%d err=%v", chDel, cacheDel, err)
	}
	evDel, err := st.PurgeOldStripeEvents(ctx, now)
	if err != nil || evDel < 1 {
		t.Fatalf("expected old stripe_events purged, got ev=%d err=%v", evDel, err)
	}

	// Logout all devices (204) & delete sync vault (204)
	mustDoJSON(t, http.MethodDelete, srv.URL+"/v1/sync", sess.AccessToken, "", http.StatusNoContent)
	mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/logout", sess.AccessToken, `{"all_devices":true}`, http.StatusNoContent)
}

func TestRouter_SelfHostedHealthzAndDisabledBilling(t *testing.T) {
	ms := store.NewMemoryStore()
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	logger := slog.New(slog.NewJSONHandler(&bytes.Buffer{}, nil))

	authSvc, _ := auth.NewService(auth.Config{
		Store: ms, Mailer: &testMailer{}, PrivateKey: priv, WebBaseURL: "http://localhost:8080", AIMonthlyQuota: config.DefaultAIMonthlyQuotaSelfHosted, SelfHosted: true, AIDisabled: true, Logger: logger,
	})
	aiSvc, _ := ai.NewService(ai.Config{
		Store: ms, SelfHosted: true, MonthlyQuota: config.DefaultAIMonthlyQuotaSelfHosted, Logger: logger,
	})
	syncSvc, _ := syncsvc.NewService(syncsvc.Config{Store: ms, SelfHosted: true, Logger: logger})

	router := NewRouter(Dependencies{
		Store: ms, Auth: authSvc, Billing: nil, AI: aiSvc, Sync: syncSvc, SelfHosted: true, Logger: logger,
	})

	rec := httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"ok":true`) || !strings.Contains(rec.Body.String(), `"self_hosted":true`) {
		t.Fatalf("self-hosted /healthz failed: %d %s", rec.Code, rec.Body.String())
	}

	// Stripe webhook disabled -> 501 billing_disabled
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/v1/webhooks/stripe", strings.NewReader(`{}`)))
	if rec.Code != http.StatusNotImplemented || !strings.Contains(rec.Body.String(), `"code":"billing_disabled"`) {
		t.Fatalf("expected 501 billing_disabled on webhook, got %d %s", rec.Code, rec.Body.String())
	}

	// Unauthenticated billing endpoints still require auth (401)
	rec = httptest.NewRecorder()
	router.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/v1/billing/checkout", strings.NewReader(`{}`)))
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 on unauthenticated checkout, got %d %s", rec.Code, rec.Body.String())
	}

	user := ms.SeedUser("billtest@example.com", nil)
	tok, err := authSvc.SignAccessToken(user, billing.SelfHostedSubscription(user.ID), time.Now().UTC())
	if err != nil {
		t.Fatalf("SignAccessToken: %v", err)
	}
	for _, ep := range []string{"/v1/billing/checkout", "/v1/billing/portal"} {
		req := httptest.NewRequest(http.MethodPost, ep, strings.NewReader(`{}`))
		req.Header.Set("Authorization", "Bearer "+tok)
		rec = httptest.NewRecorder()
		router.ServeHTTP(rec, req)
		if rec.Code != http.StatusNotImplemented || !strings.Contains(rec.Body.String(), `"code":"billing_disabled"`) {
			t.Fatalf("expected 501 billing_disabled on %s, got %d %s", ep, rec.Code, rec.Body.String())
		}
	}
}

func TestSelfHostedIntegration(t *testing.T) {
	t.Run("memory", func(t *testing.T) {
		runSelfHostedIntegrationSuite(t, store.NewMemoryStore(), "selfhost-mem@example.com")
	})

	t.Run("postgres16", func(t *testing.T) {
		dsn := os.Getenv("TEST_DATABASE_URL")
		if dsn == "" {
			t.Skip("TEST_DATABASE_URL not set; skipping Postgres 16 self-hosted integration suite")
		}
		ctx := context.Background()
		pool, err := pgxpool.New(ctx, dsn)
		if err != nil {
			t.Fatalf("pgxpool.New: %v", err)
		}
		defer pool.Close()

		st := store.NewPostgresStore(pool)
		if err := st.Ping(ctx); err != nil {
			t.Fatalf("Ping: %v", err)
		}
		if err := st.Migrate(ctx); err != nil {
			t.Fatalf("Migrate: %v", err)
		}
		runSelfHostedIntegrationSuite(t, st, "selfhost-pg@example.com")
	})
}

func runSelfHostedIntegrationSuite(t *testing.T, st store.Store, allowedEmail string) {
	t.Helper()

	var logBuf bytes.Buffer
	var logMu sync.Mutex
	logger := slog.New(slog.NewJSONHandler(&syncWriter{mu: &logMu, buf: &logBuf}, &slog.HandlerOptions{Level: slog.LevelInfo}))
	logMailer := mailer.NewLogMailer(logger)
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("GenerateKey: %v", err)
	}

	// 1. Sync-only self-hosted server (no AI keys, LogMailer, allowlist, Billing=nil)
	aiDisabledSvc, err := ai.NewService(ai.Config{
		Store:        st,
		SelfHosted:   true,
		MonthlyQuota: config.DefaultAIMonthlyQuotaSelfHosted,
		Logger:       logger,
	})
	if err != nil {
		t.Fatalf("aiDisabledSvc: %v", err)
	}
	authSvc, err := auth.NewService(auth.Config{
		Store:          st,
		Mailer:         logMailer,
		PrivateKey:     priv,
		Issuer:         "http://localhost:8080",
		WebBaseURL:     "http://localhost:8080",
		AIMonthlyQuota: config.DefaultAIMonthlyQuotaSelfHosted,
		SelfHosted:     true,
		AllowedEmails:  []string{allowedEmail},
		AIDisabled:     !aiDisabledSvc.HasProvider(),
		Logger:         logger,
	})
	if err != nil {
		t.Fatalf("authSvc: %v", err)
	}
	syncSvc, err := syncsvc.NewService(syncsvc.Config{
		Store:      st,
		SelfHosted: true,
		Logger:     logger,
	})
	if err != nil {
		t.Fatalf("syncSvc: %v", err)
	}

	router := NewRouter(Dependencies{
		Store:      st,
		Auth:       authSvc,
		Billing:    nil,
		AI:         aiDisabledSvc,
		Sync:       syncSvc,
		SelfHosted: true,
		Logger:     logger,
	})
	srv := httptest.NewServer(router)
	defer srv.Close()

	// Healthz / Readyz
	hz := mustDoJSON(t, http.MethodGet, srv.URL+"/healthz", "", "", http.StatusOK)
	if !strings.Contains(string(hz), `"self_hosted":true`) {
		t.Fatalf("expected self_hosted:true in /healthz, got %s", string(hz))
	}
	mustDoJSON(t, http.MethodGet, srv.URL+"/readyz", "", "", http.StatusOK)

	// Disallowed email -> 403 email_not_allowed
	deniedResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/start", "", `{"email":"blocked@example.com"}`, http.StatusForbidden)
	if !strings.Contains(string(deniedResp), `"email_not_allowed"`) {
		t.Fatalf("expected email_not_allowed, got %s", string(deniedResp))
	}

	// Allowed email -> 202, extract 6-digit OTP from LogMailer JSON logs
	startResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/start", "", `{"email":"`+strings.ToUpper(allowedEmail)+`"}`, http.StatusAccepted)
	var startData struct {
		ChallengeID string `json:"challenge_id"`
	}
	_ = json.Unmarshal(startResp, &startData)

	otpCode := extractOTPFromLogBuffer(t, &logMu, &logBuf, startData.ChallengeID)
	devID := uuid.NewString()
	verifyResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/verify", "",
		`{"challenge_id":"`+startData.ChallengeID+`","code":"`+otpCode+`","device_id":"`+devID+`","device_name":"selfhost-client"}`,
		http.StatusOK,
	)
	var sess struct {
		AccessToken  string `json:"access_token"`
		RefreshToken string `json:"refresh_token"`
		User         struct {
			ID     string `json:"id"`
			Plan   string `json:"plan"`
			Status string `json:"status"`
		} `json:"user"`
	}
	_ = json.Unmarshal(verifyResp, &sess)
	if sess.User.Plan != "self_hosted" || sess.User.Status != "active" {
		t.Fatalf("expected self_hosted/active user, got %+v", sess.User)
	}

	// /v1/auth/me reports self_hosted + ai_usage.limit=0 when sync-only
	meBytes := mustDoJSON(t, http.MethodGet, srv.URL+"/v1/auth/me", sess.AccessToken, "", http.StatusOK)
	var meData struct {
		Subscription struct {
			Plan   string `json:"plan"`
			Status string `json:"status"`
		} `json:"subscription"`
		AIUsage struct {
			Limit int `json:"limit"`
		} `json:"ai_usage"`
	}
	_ = json.Unmarshal(meBytes, &meData)
	if meData.Subscription.Plan != "self_hosted" || meData.Subscription.Status != "active" || meData.AIUsage.Limit != 0 {
		t.Fatalf("unexpected /v1/auth/me in sync-only mode: %s", string(meBytes))
	}

	// /v1/ai/scam-check returns 503 ai_not_configured in sync-only mode
	aiErr := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/ai/scam-check", sess.AccessToken, `{"context":{"body_text":"hi"}}`, http.StatusServiceUnavailable)
	if !strings.Contains(string(aiErr), `"ai_not_configured"`) {
		t.Fatalf("expected ai_not_configured, got %s", string(aiErr))
	}

	// Sync works without Stripe subscription
	nonce := base64.StdEncoding.EncodeToString(make([]byte, 24))
	salt := base64.StdEncoding.EncodeToString(make([]byte, 16))
	cipher := base64.StdEncoding.EncodeToString([]byte("self-hosted-encrypted-vault"))
	snapBody, _ := json.Marshal(map[string]any{
		"kind": "snapshot", "base_seq": 0, "schema_version": 1, "key_version": 1,
		"kdf_salt_b64": salt, "alg": "xchacha20-poly1305", "nonce_b64": nonce, "ciphertext_b64": cipher,
	})
	pushBytes := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/sync", sess.AccessToken, string(snapBody), http.StatusOK)
	var pushOut struct {
		NewSeq int64 `json:"new_seq"`
	}
	_ = json.Unmarshal(pushBytes, &pushOut)
	getSyncBytes := mustDoJSON(t, http.MethodGet, srv.URL+"/v1/sync?since_seq=0&include_snapshot=true", sess.AccessToken, "", http.StatusOK)
	var syncState struct {
		LatestSeq int64           `json:"latest_seq"`
		Snapshot  json.RawMessage `json:"snapshot"`
	}
	_ = json.Unmarshal(getSyncBytes, &syncState)
	if pushOut.NewSeq <= 0 || syncState.LatestSeq != pushOut.NewSeq || len(syncState.Snapshot) == 0 || string(syncState.Snapshot) == "null" {
		t.Fatalf("expected sync latest_seq=%d and snapshot, got %s", pushOut.NewSeq, string(getSyncBytes))
	}

	// Billing routes return 501 billing_disabled
	for _, ep := range []string{"/v1/billing/checkout", "/v1/billing/portal"} {
		bResp := mustDoJSON(t, http.MethodPost, srv.URL+ep, sess.AccessToken, `{}`, http.StatusNotImplemented)
		if !strings.Contains(string(bResp), `"billing_disabled"`) {
			t.Fatalf("expected billing_disabled on %s, got %s", ep, string(bResp))
		}
	}
	whResp := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/webhooks/stripe", "", `{}`, http.StatusNotImplemented)
	if !strings.Contains(string(whResp), `"billing_disabled"`) {
		t.Fatalf("expected billing_disabled on webhook, got %s", string(whResp))
	}

	// Refresh preserves self_hosted/active
	rotBytes := mustDoJSON(t, http.MethodPost, srv.URL+"/v1/auth/refresh", "", `{"refresh_token":"`+sess.RefreshToken+`","device_id":"`+devID+`"}`, http.StatusOK)
	var rotData struct {
		AccessToken string `json:"access_token"`
		User        struct {
			Plan   string `json:"plan"`
			Status string `json:"status"`
		} `json:"user"`
	}
	_ = json.Unmarshal(rotBytes, &rotData)
	if rotData.User.Plan != "self_hosted" || rotData.User.Status != "active" {
		t.Fatalf("expected self_hosted/active after refresh, got %+v", rotData.User)
	}

	// 2. Self-hosted with OpenAI-compatible AI endpoint (e.g., Ollama without API key)
	ollamaSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode(map[string]any{
			"choices": []map[string]any{{
				"message": map[string]string{
					"content": `{"verdict":"safe","confidence":0.94,"red_flags":[],"summary":"Normal message."}`,
				},
			}},
			"usage": map[string]int{"prompt_tokens": 200, "completion_tokens": 40},
		})
	}))
	defer ollamaSrv.Close()

	aiEnabledSvc, err := ai.NewService(ai.Config{
		Store:             st,
		SelfHosted:        true,
		OpenRouterModel:   "llama3.1",
		OpenRouterBaseURL: ollamaSrv.URL,
		MonthlyQuota:      config.DefaultAIMonthlyQuotaSelfHosted,
		Logger:            logger,
	})
	if err != nil {
		t.Fatalf("aiEnabledSvc: %v", err)
	}
	authWithAISvc, err := auth.NewService(auth.Config{
		Store:          st,
		Mailer:         logMailer,
		PrivateKey:     priv,
		Issuer:         "http://localhost:8080",
		WebBaseURL:     "http://localhost:8080",
		AIMonthlyQuota: config.DefaultAIMonthlyQuotaSelfHosted,
		SelfHosted:     true,
		AllowedEmails:  []string{allowedEmail},
		AIDisabled:     !aiEnabledSvc.HasProvider(),
		Logger:         logger,
	})
	if err != nil {
		t.Fatalf("authWithAISvc: %v", err)
	}
	aiRouter := NewRouter(Dependencies{
		Store:      st,
		Auth:       authWithAISvc,
		Billing:    nil,
		AI:         aiEnabledSvc,
		Sync:       syncSvc,
		SelfHosted: true,
		Logger:     logger,
	})
	aiSrv := httptest.NewServer(aiRouter)
	defer aiSrv.Close()

	meWithAI := mustDoJSON(t, http.MethodGet, aiSrv.URL+"/v1/auth/me", rotData.AccessToken, "", http.StatusOK)
	_ = json.Unmarshal(meWithAI, &meData)
	if meData.AIUsage.Limit != config.DefaultAIMonthlyQuotaSelfHosted {
		t.Fatalf("expected ai_usage.limit=%d, got %s", config.DefaultAIMonthlyQuotaSelfHosted, string(meWithAI))
	}

	scamResp := mustDoJSON(t, http.MethodPost, aiSrv.URL+"/v1/ai/scam-check", rotData.AccessToken,
		`{"message_fingerprint":"sha256:selfhost1","context":{"body_text":"quarterly update"}}`, http.StatusOK,
	)
	if !strings.Contains(string(scamResp), `"verdict":"safe"`) {
		t.Fatalf("expected safe verdict from OpenAI-compatible AI endpoint, got %s", string(scamResp))
	}

	// Cleanup vault & logout
	mustDoJSON(t, http.MethodDelete, aiSrv.URL+"/v1/sync", rotData.AccessToken, "", http.StatusNoContent)
	mustDoJSON(t, http.MethodPost, aiSrv.URL+"/v1/auth/logout", rotData.AccessToken, `{"all_devices":true}`, http.StatusNoContent)
}

func extractOTPFromLogBuffer(t *testing.T, mu *sync.Mutex, buf *bytes.Buffer, challengeID string) string {
	t.Helper()
	mu.Lock()
	raw := buf.String()
	mu.Unlock()
	for _, line := range strings.Split(strings.TrimSpace(raw), "\n") {
		if strings.TrimSpace(line) == "" {
			continue
		}
		var entry struct {
			Msg         string `json:"msg"`
			Code        string `json:"code"`
			ChallengeID string `json:"challenge_id"`
		}
		if err := json.Unmarshal([]byte(line), &entry); err == nil &&
			entry.Msg == "self-hosted auth login code" &&
			entry.ChallengeID == challengeID {
			return entry.Code
		}
	}
	t.Fatalf("OTP for challenge %s not found in log output:\n%s", challengeID, raw)
	return ""
}

func mustDoJSON(t *testing.T, method, url, bearer, body string, wantStatus int) []byte {
	t.Helper()
	var rBody *strings.Reader
	if body != "" {
		rBody = strings.NewReader(body)
	} else {
		rBody = strings.NewReader("")
	}
	req, err := http.NewRequest(method, url, rBody)
	if err != nil {
		t.Fatalf("NewRequest: %v", err)
	}
	if body != "" {
		req.Header.Set("Content-Type", "application/json")
	}
	if bearer != "" {
		req.Header.Set("Authorization", "Bearer "+bearer)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("%s %s failed: %v", method, url, err)
	}
	defer resp.Body.Close()
	var buf bytes.Buffer
	_, _ = buf.ReadFrom(resp.Body)
	if resp.StatusCode != wantStatus {
		t.Fatalf("%s %s: expected status %d, got %d: %s", method, url, wantStatus, resp.StatusCode, buf.String())
	}
	return buf.Bytes()
}

func doSignedWebhookHTTP(t *testing.T, url, secret string, payload []byte, wantStatus int) []byte {
	t.Helper()
	signed := webhook.GenerateTestSignedPayload(&webhook.UnsignedPayload{
		Payload: payload,
		Secret:  secret,
	})
	req, _ := http.NewRequest(http.MethodPost, url, bytes.NewReader(signed.Payload))
	req.Header.Set("Stripe-Signature", signed.Header)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("webhook POST failed: %v", err)
	}
	defer resp.Body.Close()
	var buf bytes.Buffer
	_, _ = buf.ReadFrom(resp.Body)
	if resp.StatusCode != wantStatus {
		t.Fatalf("webhook expected %d, got %d: %s", wantStatus, resp.StatusCode, buf.String())
	}
	return buf.Bytes()
}

type syncWriter struct {
	mu  *sync.Mutex
	buf *bytes.Buffer
}

func (w *syncWriter) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.buf.Write(p)
}
