package ai

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
)

const (
	MaxAIRequestBytes = 16 * 1024
	MaxBodyTextRunes  = 3500
	CacheTTL          = 24 * time.Hour
	MaxUpstreamBytes  = 1 << 20
)

// Exact system prompt aligned with src/scam_shield.cpp ScamShield::runAiVerification().
const scamShieldSystemPrompt = `You are Mailien Scam Shield, an email security analyst. Analyze the email metadata, local contact-match context, and message text for phishing, impersonation, gift-card/wire fraud, or account-takeover scams. Distinguish true scams (e.g., lookalike sender impersonating a known contact asking for gift cards/money/credentials) from normal friendly or business emails. Respond ONLY with a valid JSON object matching this exact schema: {"verdict": "safe" | "suspicious" | "likely_scam", "confidence": 0.0-1.0, "red_flags": ["short bullet"], "summary": "1-2 plain-English sentences explaining why."}`

// Service implements POST /v1/ai/scam-check.
type Service struct {
	store             store.Store
	selfHosted        bool
	geminiAPIKey      string
	geminiModel       string
	geminiBaseURL     string
	openRouterAPIKey  string
	openRouterModel   string
	openRouterBaseURL string
	monthlyQuota      int
	httpClient        *http.Client
	logger            *slog.Logger
	nowFunc           func() time.Time
}

// Config configures the AI Service.
type Config struct {
	Store             store.Store
	SelfHosted        bool
	GeminiAPIKey      string
	GeminiModel       string
	GeminiBaseURL     string
	OpenRouterAPIKey  string
	OpenRouterModel   string
	OpenRouterBaseURL string
	MonthlyQuota      int
	HTTPClient        *http.Client
	Logger            *slog.Logger
	NowFunc           func() time.Time
}

// NewService constructs a new AI scam-check Service.
func NewService(cfg Config) (*Service, error) {
	if cfg.Store == nil {
		return nil, errors.New("ai store is required")
	}
	if cfg.MonthlyQuota <= 0 {
		return nil, errors.New("ai monthly quota must be positive")
	}
	client := cfg.HTTPClient
	if client == nil {
		client = &http.Client{Timeout: 25 * time.Second}
	}
	logger := cfg.Logger
	if logger == nil {
		logger = slog.Default()
	}
	nowFn := cfg.NowFunc
	if nowFn == nil {
		nowFn = func() time.Time { return time.Now().UTC() }
	}
	return &Service{
		store:             cfg.Store,
		selfHosted:        cfg.SelfHosted,
		geminiAPIKey:      cfg.GeminiAPIKey,
		geminiModel:       cfg.GeminiModel,
		geminiBaseURL:     strings.TrimRight(cfg.GeminiBaseURL, "/"),
		openRouterAPIKey:  cfg.OpenRouterAPIKey,
		openRouterModel:   cfg.OpenRouterModel,
		openRouterBaseURL: strings.TrimRight(cfg.OpenRouterBaseURL, "/"),
		monthlyQuota:      cfg.MonthlyQuota,
		httpClient:        client,
		logger:            logger,
		nowFunc:           nowFn,
	}, nil
}

// HasProvider reports whether at least one managed AI upstream is configured.
func (s *Service) HasProvider() bool {
	return s.geminiAPIKey != "" || s.hasOpenAICompatibleProvider()
}

func (s *Service) hasOpenAICompatibleProvider() bool {
	if s.openRouterAPIKey != "" {
		return true
	}
	return s.selfHosted &&
		s.openRouterBaseURL != "" &&
		!strings.EqualFold(s.openRouterBaseURL, "https://openrouter.ai/api/v1") &&
		s.openRouterModel != ""
}

// ScamContext mirrors the sanitized contextObj built by desktop ScamShield.
type ScamContext struct {
	FromName                         string   `json:"from_name"`
	FromEmail                        string   `json:"from_email"`
	ReplyTo                          string   `json:"reply_to"`
	ReturnPath                       string   `json:"return_path"`
	AuthResults                      string   `json:"auth_results"`
	Subject                          string   `json:"subject"`
	IsEstablishedCorrespondent       bool     `json:"is_established_correspondent"`
	KnownContactEmailsForDisplayName []string `json:"known_contact_emails_for_display_name,omitempty"`
	LocalHeuristicScore              int      `json:"local_heuristic_score"`
	LocalHeuristicFlags              []string `json:"local_heuristic_flags"`
	LinkHosts                        []string `json:"link_hosts"`
	BodyText                         string   `json:"body_text"`
}

type scamCheckRequest struct {
	MessageFingerprint string      `json:"message_fingerprint"`
	ForceFresh         bool        `json:"force_fresh"`
	Context            ScamContext `json:"context"`
}

type scamCheckUsage struct {
	Used  int `json:"used"`
	Limit int `json:"limit"`
}

type scamCheckResponse struct {
	Verdict    string         `json:"verdict"`
	Confidence float64        `json:"confidence"`
	RedFlags   []string       `json:"red_flags"`
	Summary    string         `json:"summary"`
	Model      string         `json:"model"`
	Cached     bool           `json:"cached"`
	Usage      scamCheckUsage `json:"usage"`
}

// HandleScamCheck implements POST /v1/ai/scam-check.
// Zero email bodies, subjects, or context payloads are logged or persisted.
func (s *Service) HandleScamCheck(w http.ResponseWriter, r *http.Request) {
	started := time.Now()
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	now := s.nowFunc()
	_, sub, err := s.store.GetUserAndSubscription(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrAccountDeleted) {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Account not active.", 0)
			return
		}
		s.logger.Error("ai load subscription failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to verify subscription.", 0)
		return
	}

	if s.selfHosted {
		sub = billing.SelfHostedSubscription(userID)
	}
	if !billing.CanUseAI(sub, now) {
		httpx.WriteError(w, http.StatusPaymentRequired, "subscription_inactive", "Active Mailien Pro subscription required for Managed AI Scam Shield.", 0)
		return
	}
	if !s.HasProvider() {
		httpx.WriteError(
			w,
			http.StatusServiceUnavailable,
			"ai_not_configured",
			"Managed AI is not configured on this self-hosted server. Set GEMINI_API_KEY, OPENROUTER_API_KEY, or an OpenAI-compatible endpoint, or use local BYOK in Mailien Settings.",
			0,
		)
		return
	}

	var req scamCheckRequest
	if err := httpx.ReadJSONLimited(w, r, MaxAIRequestBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body exceeds 16 KB limit.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	// Defensive truncation to 3,500 chars; normalize slices to avoid null arrays in prompt.
	req.Context.BodyText = truncateBodyText(req.Context.BodyText, MaxBodyTextRunes)
	if req.Context.LocalHeuristicFlags == nil {
		req.Context.LocalHeuristicFlags = []string{}
	}
	if req.Context.LinkHosts == nil {
		req.Context.LinkHosts = []string{}
	}

	fingerprint := strings.TrimSpace(req.MessageFingerprint)
	if len(fingerprint) > 128 {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "message_fingerprint exceeds maximum length.", 0)
		return
	}

	periodYM := now.UTC().Format("2006-01")
	resetAt := nextMonthStartUTC(now)

	// 24h multi-machine verdict deduplication cache check (no quota charged on hit).
	if !req.ForceFresh && fingerprint != "" {
		cachedVerdict, err := s.store.GetCachedAIVerdict(r.Context(), userID, fingerprint, now)
		if err != nil {
			s.logger.Error("ai verdict cache lookup failed", "user_id", userID.String(), "error", err)
		} else if cachedVerdict != nil {
			usage, uErr := s.store.GetAIUsageMonthly(r.Context(), userID, periodYM)
			used := 0
			if uErr == nil {
				used = usage.RequestsCount
			}
			setQuotaHeaders(w, s.monthlyQuota, used, resetAt)
			s.logger.Info("ai scam check",
				"user_id", userID.String(),
				"latency_ms", time.Since(started).Milliseconds(),
				"status_code", http.StatusOK,
				"model", cachedVerdict.Model,
				"input_tokens", 0,
				"output_tokens", 0,
				"cached", true,
			)
			httpx.WriteJSON(w, http.StatusOK, scamCheckResponse{
				Verdict:    cachedVerdict.Verdict,
				Confidence: cachedVerdict.Confidence,
				RedFlags:   cachedVerdict.RedFlags,
				Summary:    cachedVerdict.Summary,
				Model:      cachedVerdict.Model,
				Cached:     true,
				Usage:      scamCheckUsage{Used: used, Limit: s.monthlyQuota},
			})
			return
		}
	}

	usedAfterReserve, err := s.store.ReserveAIQuota(r.Context(), userID, periodYM, s.monthlyQuota)
	if err != nil {
		if errors.Is(err, store.ErrQuotaExceeded) {
			retryAfter := int(resetAt.Sub(now).Seconds())
			if retryAfter < 1 {
				retryAfter = 1
			}
			setQuotaHeaders(w, s.monthlyQuota, s.monthlyQuota, resetAt)
			httpx.WriteError(
				w,
				http.StatusTooManyRequests,
				"quota_exceeded",
				fmt.Sprintf("Monthly Mailien Pro AI check limit (%d) reached.", s.monthlyQuota),
				retryAfter,
			)
			return
		}
		s.logger.Error("reserve ai quota failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to meter AI usage.", 0)
		return
	}

	userPromptBytes, err := json.Marshal(req.Context)
	if err != nil {
		_ = s.store.ReleaseAIQuota(r.Context(), userID, periodYM)
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid context object.", 0)
		return
	}

	verdict, inTok, outTok, err := s.inferWithFallback(r.Context(), string(userPromptBytes))
	if err != nil {
		_ = s.store.ReleaseAIQuota(r.Context(), userID, periodYM)
		setQuotaHeaders(w, s.monthlyQuota, usedAfterReserve-1, resetAt)
		s.logger.Warn("ai scam check upstream unavailable",
			"user_id", userID.String(),
			"latency_ms", time.Since(started).Milliseconds(),
			"status_code", http.StatusBadGateway,
			"cached", false,
		)
		httpx.WriteError(w, http.StatusBadGateway, "upstream_ai_unavailable", "AI verification upstreams are currently unavailable.", 0)
		return
	}

	costMicroUSD := (inTok*3 + outTok*25) / 10
	if err := s.store.RecordAIUsageTokens(r.Context(), userID, periodYM, inTok, outTok, costMicroUSD); err != nil {
		s.logger.Error("record ai tokens failed", "user_id", userID.String(), "error", err)
	}

	if fingerprint != "" {
		if err := s.store.PutCachedAIVerdict(r.Context(), userID, fingerprint, verdict, now.Add(CacheTTL)); err != nil {
			s.logger.Error("cache ai verdict failed", "user_id", userID.String(), "error", err)
		}
	}

	setQuotaHeaders(w, s.monthlyQuota, usedAfterReserve, resetAt)
	s.logger.Info("ai scam check",
		"user_id", userID.String(),
		"latency_ms", time.Since(started).Milliseconds(),
		"status_code", http.StatusOK,
		"model", verdict.Model,
		"input_tokens", inTok,
		"output_tokens", outTok,
		"cached", false,
	)

	httpx.WriteJSON(w, http.StatusOK, scamCheckResponse{
		Verdict:    verdict.Verdict,
		Confidence: verdict.Confidence,
		RedFlags:   verdict.RedFlags,
		Summary:    verdict.Summary,
		Model:      verdict.Model,
		Cached:     false,
		Usage:      scamCheckUsage{Used: usedAfterReserve, Limit: s.monthlyQuota},
	})
}

func (s *Service) inferWithFallback(ctx context.Context, userPrompt string) (store.AIVerdict, int64, int64, error) {
	if s.geminiAPIKey != "" {
		v, inTok, outTok, err := s.callGemini(ctx, userPrompt)
		if err == nil {
			return v, inTok, outTok, nil
		}
	}
	if s.hasOpenAICompatibleProvider() {
		v, inTok, outTok, err := s.callOpenRouter(ctx, userPrompt)
		if err == nil {
			return v, inTok, outTok, nil
		}
	}
	return store.AIVerdict{}, 0, 0, errors.New("all AI upstreams failed")
}

func (s *Service) callGemini(ctx context.Context, userPrompt string) (store.AIVerdict, int64, int64, error) {
	endpoint := fmt.Sprintf("%s/models/%s:generateContent", s.geminiBaseURL, s.geminiModel)
	payload := map[string]any{
		"systemInstruction": map[string]any{
			"parts": []map[string]string{{"text": scamShieldSystemPrompt}},
		},
		"contents": []map[string]any{
			{
				"role":  "user",
				"parts": []map[string]string{{"text": userPrompt}},
			},
		},
		"generationConfig": map[string]any{
			"temperature":      0.1,
			"responseMimeType": "application/json",
			"thinkingConfig": map[string]int{
				"thinkingBudget": 0,
			},
		},
	}

	rawReq, err := json.Marshal(payload)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}

	req, err := http.NewRequestWithContext(ctx, http.MethodPost, endpoint, bytes.NewReader(rawReq))
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("x-goog-api-key", s.geminiAPIKey)

	resp, err := s.httpClient.Do(req)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	defer resp.Body.Close()

	body, err := io.ReadAll(io.LimitReader(resp.Body, MaxUpstreamBytes))
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return store.AIVerdict{}, 0, 0, fmt.Errorf("gemini status %d", resp.StatusCode)
	}

	var parsed struct {
		Candidates []struct {
			Content struct {
				Parts []struct {
					Text string `json:"text"`
				} `json:"parts"`
			} `json:"content"`
		} `json:"candidates"`
		UsageMetadata struct {
			PromptTokenCount     int64 `json:"promptTokenCount"`
			CandidatesTokenCount int64 `json:"candidatesTokenCount"`
		} `json:"usageMetadata"`
	}
	if err := json.Unmarshal(body, &parsed); err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	if len(parsed.Candidates) == 0 || len(parsed.Candidates[0].Content.Parts) == 0 {
		return store.AIVerdict{}, 0, 0, errors.New("gemini empty candidates")
	}

	v, err := parseVerdictJSON(parsed.Candidates[0].Content.Parts[0].Text, s.geminiModel)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	return v, parsed.UsageMetadata.PromptTokenCount, parsed.UsageMetadata.CandidatesTokenCount, nil
}

func (s *Service) callOpenRouter(ctx context.Context, userPrompt string) (store.AIVerdict, int64, int64, error) {
	endpoint := s.openRouterBaseURL + "/chat/completions"
	isOpenRouter := !s.selfHosted || strings.Contains(strings.ToLower(s.openRouterBaseURL), "openrouter.ai")
	payload := map[string]any{
		"model":       s.openRouterModel,
		"temperature": 0.1,
		"response_format": map[string]string{
			"type": "json_object",
		},
		"messages": []map[string]string{
			{"role": "system", "content": scamShieldSystemPrompt},
			{"role": "user", "content": userPrompt},
		},
	}
	if isOpenRouter {
		payload["provider"] = map[string]string{
			"data_collection": "deny",
		}
	}

	rawReq, err := json.Marshal(payload)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}

	req, err := http.NewRequestWithContext(ctx, http.MethodPost, endpoint, bytes.NewReader(rawReq))
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	req.Header.Set("Content-Type", "application/json")
	if s.openRouterAPIKey != "" {
		req.Header.Set("Authorization", "Bearer "+s.openRouterAPIKey)
	}
	if isOpenRouter {
		req.Header.Set("HTTP-Referer", "https://mailien.caballus.tech")
		req.Header.Set("X-Title", "Mailien Scam Shield")
	}

	resp, err := s.httpClient.Do(req)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	defer resp.Body.Close()

	body, err := io.ReadAll(io.LimitReader(resp.Body, MaxUpstreamBytes))
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return store.AIVerdict{}, 0, 0, fmt.Errorf("openrouter status %d", resp.StatusCode)
	}

	var parsed struct {
		Choices []struct {
			Message struct {
				Content string `json:"content"`
			} `json:"message"`
		} `json:"choices"`
		Usage struct {
			PromptTokens     int64 `json:"prompt_tokens"`
			CompletionTokens int64 `json:"completion_tokens"`
		} `json:"usage"`
	}
	if err := json.Unmarshal(body, &parsed); err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	if len(parsed.Choices) == 0 {
		return store.AIVerdict{}, 0, 0, errors.New("openrouter empty choices")
	}

	v, err := parseVerdictJSON(parsed.Choices[0].Message.Content, s.openRouterModel)
	if err != nil {
		return store.AIVerdict{}, 0, 0, err
	}
	return v, parsed.Usage.PromptTokens, parsed.Usage.CompletionTokens, nil
}

func parseVerdictJSON(rawText, model string) (store.AIVerdict, error) {
	cleaned := extractJSONObject(rawText)
	var out struct {
		Verdict    string   `json:"verdict"`
		Confidence float64  `json:"confidence"`
		RedFlags   []string `json:"red_flags"`
		Summary    string   `json:"summary"`
	}
	if err := json.Unmarshal([]byte(cleaned), &out); err != nil {
		return store.AIVerdict{}, err
	}
	normVerdict, ok := normalizeVerdict(out.Verdict)
	if !ok {
		return store.AIVerdict{}, fmt.Errorf("unrecognized verdict %q", out.Verdict)
	}
	conf := out.Confidence
	if conf < 0 {
		conf = 0
	} else if conf > 1 {
		conf = 1
	}
	flags := make([]string, 0, len(out.RedFlags))
	for _, f := range out.RedFlags {
		if trimmed := strings.TrimSpace(f); trimmed != "" {
			flags = append(flags, trimmed)
		}
	}
	return store.AIVerdict{
		Verdict:    normVerdict,
		Confidence: conf,
		RedFlags:   flags,
		Summary:    strings.TrimSpace(out.Summary),
		Model:      model,
	}, nil
}

func extractJSONObject(raw string) string {
	trimmed := strings.TrimSpace(raw)
	if strings.HasPrefix(trimmed, "```") {
		if nl := strings.IndexByte(trimmed, '\n'); nl > 0 {
			trimmed = trimmed[nl+1:]
		}
		if end := strings.LastIndex(trimmed, "```"); end >= 0 {
			trimmed = trimmed[:end]
		}
		trimmed = strings.TrimSpace(trimmed)
	}
	start := strings.IndexByte(trimmed, '{')
	end := strings.LastIndexByte(trimmed, '}')
	if start >= 0 && end > start {
		return trimmed[start : end+1]
	}
	return trimmed
}

func normalizeVerdict(raw string) (string, bool) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "likely_scam", "scam", "high":
		return "likely_scam", true
	case "suspicious", "medium", "caution":
		return "suspicious", true
	case "safe", "low":
		return "safe", true
	default:
		return "", false
	}
}

func truncateBodyText(s string, maxRunes int) string {
	if utf8.RuneCountInString(s) <= maxRunes {
		return s
	}
	const suffix = "\n...[truncated]"
	runes := []rune(s)
	keep := maxRunes - utf8.RuneCountInString(suffix)
	if keep < 0 {
		keep = 0
	}
	return string(runes[:keep]) + suffix
}

func nextMonthStartUTC(now time.Time) time.Time {
	u := now.UTC()
	return time.Date(u.Year(), u.Month()+1, 1, 0, 0, 0, 0, time.UTC)
}

func setQuotaHeaders(w http.ResponseWriter, limit, used int, resetAt time.Time) {
	rem := limit - used
	if rem < 0 {
		rem = 0
	}
	w.Header().Set("X-Quota-Limit", strconv.Itoa(limit))
	w.Header().Set("X-Quota-Remaining", strconv.Itoa(rem))
	w.Header().Set("X-Quota-Reset", strconv.FormatInt(resetAt.Unix(), 10))
}
