package ai

import (
	"bytes"
	"encoding/json"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
)

func TestScamCheck_GeminiCacheQuotaFallbackAndZeroContentLogging(t *testing.T) {
	now := time.Date(2026, 12, 13, 15, 0, 0, 0, time.UTC)
	ms := store.NewMemoryStore()
	freeUser := ms.SeedUser("free@example.com", nil)
	proUser := ms.SeedUser("pro@example.com", &store.Subscription{
		PlanTier: "pro_monthly",
		Status:   "active",
	})

	var geminiCalls atomic.Int32
	var openRouterCalls atomic.Int32
	var failGemini atomic.Bool
	var failOpenRouter atomic.Bool
	var lastGeminiBodyLen int

	geminiSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		geminiCalls.Add(1)
		if failGemini.Load() {
			w.WriteHeader(http.StatusInternalServerError)
			return
		}
		if r.Header.Get("x-goog-api-key") != "gem-secret" {
			t.Fatalf("missing x-goog-api-key header")
		}
		raw, _ := io.ReadAll(r.Body)
		var body struct {
			SystemInstruction struct {
				Parts []struct {
					Text string `json:"text"`
				} `json:"parts"`
			} `json:"systemInstruction"`
			Contents []struct {
				Parts []struct {
					Text string `json:"text"`
				} `json:"parts"`
			} `json:"contents"`
			GenerationConfig struct {
				ResponseMimeType string `json:"responseMimeType"`
				ThinkingConfig   struct {
					ThinkingBudget int `json:"thinkingBudget"`
				} `json:"thinkingConfig"`
			} `json:"generationConfig"`
		}
		if err := json.Unmarshal(raw, &body); err != nil {
			t.Fatalf("unmarshal gemini request: %v", err)
		}
		if body.GenerationConfig.ResponseMimeType != "application/json" {
			t.Fatalf("expected application/json, got %q", body.GenerationConfig.ResponseMimeType)
		}
		if body.GenerationConfig.ThinkingConfig.ThinkingBudget != 0 {
			t.Fatalf("expected thinkingBudget=0, got %d", body.GenerationConfig.ThinkingConfig.ThinkingBudget)
		}
		if !strings.Contains(body.SystemInstruction.Parts[0].Text, "Mailien Scam Shield") {
			t.Fatalf("unexpected system prompt")
		}
		var ctxPayload ScamContext
		_ = json.Unmarshal([]byte(body.Contents[0].Parts[0].Text), &ctxPayload)
		lastGeminiBodyLen = len([]rune(ctxPayload.BodyText))

		_ = json.NewEncoder(w).Encode(map[string]any{
			"candidates": []map[string]any{{
				"content": map[string]any{
					"parts": []map[string]string{{
						"text": `{"verdict":"likely_scam","confidence":0.95,"red_flags":["Asks for Apple gift cards"],"summary":"Likely gift-card impersonation scam."}`,
					}},
				},
			}},
			"usageMetadata": map[string]int{
				"promptTokenCount":     520,
				"candidatesTokenCount": 95,
			},
		})
	}))
	defer geminiSrv.Close()

	openRouterSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		openRouterCalls.Add(1)
		if failOpenRouter.Load() {
			w.WriteHeader(http.StatusBadGateway)
			return
		}
		raw, _ := io.ReadAll(r.Body)
		var body struct {
			Provider map[string]string `json:"provider"`
		}
		_ = json.Unmarshal(raw, &body)
		if body.Provider["data_collection"] != "deny" {
			t.Fatalf("expected provider.data_collection=deny, got %+v", body.Provider)
		}
		_ = json.NewEncoder(w).Encode(map[string]any{
			"choices": []map[string]any{{
				"message": map[string]string{
					"content": `{"verdict":"suspicious","confidence":0.62,"red_flags":["Unverified sender"],"summary":"Suspicious request."}`,
				},
			}},
			"usage": map[string]int{
				"prompt_tokens":     400,
				"completion_tokens": 60,
			},
		})
	}))
	defer openRouterSrv.Close()

	var logBuf bytes.Buffer
	logger := slog.New(slog.NewJSONHandler(&logBuf, &slog.HandlerOptions{Level: slog.LevelDebug}))

	svc, err := NewService(Config{
		Store:             ms,
		GeminiAPIKey:      "gem-secret",
		GeminiModel:       "gemini-2.5-flash",
		GeminiBaseURL:     geminiSrv.URL,
		OpenRouterAPIKey:  "or-secret",
		OpenRouterModel:   "google/gemini-2.5-flash",
		OpenRouterBaseURL: openRouterSrv.URL,
		MonthlyQuota:      2,
		Logger:            logger,
		NowFunc:           func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	// 1. Free user -> 402
	req := httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", strings.NewReader(`{"context":{"body_text":"hi"}}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), freeUser.ID))
	rec := httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusPaymentRequired {
		t.Fatalf("expected 402 for free user, got %d", rec.Code)
	}

	// 2. > 16 KB body -> 413
	oversize := strings.Repeat("a", 17*1024)
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", strings.NewReader(`{"context":{"body_text":"`+oversize+`"}}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("expected 413, got %d", rec.Code)
	}

	// 3. Body > 3,500 chars gets truncated defensively; cache misses -> calls Gemini
	secretSubject := "CONFIDENTIAL_SUBJECT_DO_NOT_LOG"
	longBody := "SECRET_BODY_MARKER_" + strings.Repeat("x", 4000)
	payload, _ := json.Marshal(map[string]any{
		"message_fingerprint": "sha256:msg1",
		"force_fresh":         false,
		"context": map[string]any{
			"from_email": "scammer@gmail.com",
			"subject":    secretSubject,
			"body_text":  longBody,
		},
	})
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", bytes.NewReader(payload))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
	if lastGeminiBodyLen > 3500 {
		t.Fatalf("expected body_text truncated <= 3500 runes, got %d", lastGeminiBodyLen)
	}
	if rec.Header().Get("X-Quota-Limit") != "2" || rec.Header().Get("X-Quota-Remaining") != "1" || rec.Header().Get("X-Quota-Reset") == "" {
		t.Fatalf("missing/invalid quota headers: %+v", rec.Header())
	}

	var resp scamCheckResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &resp)
	if resp.Verdict != "likely_scam" || resp.Cached || resp.Usage.Used != 1 || resp.Usage.Limit != 2 {
		t.Fatalf("unexpected response: %+v", resp)
	}

	// 4. Same fingerprint -> 24h cache hit, no Gemini call, usage stays 1
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", bytes.NewReader(payload))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusOK || geminiCalls.Load() != 1 {
		t.Fatalf("expected cache hit (code=%d geminiCalls=%d)", rec.Code, geminiCalls.Load())
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &resp)
	if !resp.Cached || resp.Usage.Used != 1 {
		t.Fatalf("expected cached=true and used=1, got %+v", resp)
	}

	// 5. Gemini fails, force_fresh=true -> OpenRouter fallback, usage becomes 2
	failGemini.Store(true)
	freshPayload, _ := json.Marshal(map[string]any{
		"message_fingerprint": "sha256:msg1",
		"force_fresh":         true,
		"context":             map[string]any{"body_text": "please send money"},
	})
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", bytes.NewReader(freshPayload))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusOK || openRouterCalls.Load() != 1 {
		t.Fatalf("expected OpenRouter fallback 200, got code=%d orCalls=%d body=%s", rec.Code, openRouterCalls.Load(), rec.Body.String())
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &resp)
	if resp.Verdict != "suspicious" || resp.Usage.Used != 2 {
		t.Fatalf("unexpected fallback response: %+v", resp)
	}

	// 6. Quota exhausted (used == 2 == limit) -> 429 with Retry-After
	otherPayload := `{"message_fingerprint":"sha256:msg2","context":{"body_text":"hello"}}`
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", strings.NewReader(otherPayload))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusTooManyRequests || rec.Header().Get("Retry-After") == "" {
		t.Fatalf("expected 429 with Retry-After, got code=%d body=%s", rec.Code, rec.Body.String())
	}

	// 7. Both upstreams fail -> 502 and quota is refunded
	svc.monthlyQuota = 5
	failOpenRouter.Store(true)
	req = httptest.NewRequest(http.MethodPost, "/v1/ai/scam-check", strings.NewReader(otherPayload))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleScamCheck(rec, req)
	if rec.Code != http.StatusBadGateway {
		t.Fatalf("expected 502, got %d: %s", rec.Code, rec.Body.String())
	}
	usage, _ := ms.GetAIUsageMonthly(req.Context(), proUser.ID, now.Format("2006-01"))
	if usage.RequestsCount != 2 {
		t.Fatalf("expected quota refunded back to 2, got %d", usage.RequestsCount)
	}

	// 8. Verify zero email bodies or subjects ever logged
	logs := logBuf.String()
	if strings.Contains(logs, secretSubject) || strings.Contains(logs, "SECRET_BODY_MARKER_") || strings.Contains(logs, "scammer@gmail.com") {
		t.Fatalf("email content leaked into logs: %s", logs)
	}
}
