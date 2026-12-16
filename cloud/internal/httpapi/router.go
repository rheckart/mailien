package httpapi

import (
	"context"
	"fmt"
	"log/slog"
	"net/http"
	"time"

	"github.com/go-chi/chi/v5"
	"github.com/go-chi/chi/v5/middleware"
	"github.com/rheckart/mailien/cloud/internal/ai"
	"github.com/rheckart/mailien/cloud/internal/auth"
	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
	syncsvc "github.com/rheckart/mailien/cloud/internal/sync"
)

// Dependencies bundles all services mounted onto the HTTP router.
type Dependencies struct {
	Store      store.Store
	Auth       *auth.Service
	Billing    *billing.Service
	AI         *ai.Service
	Sync       *syncsvc.Service
	SelfHosted bool
	Logger     *slog.Logger
}

// NewRouter builds the chi router with privacy-safe logging, panic recovery,
// health endpoints, and all Tier 1 Mailien Cloud API routes.
func NewRouter(deps Dependencies) http.Handler {
	logger := deps.Logger
	if logger == nil {
		logger = slog.Default()
	}

	r := chi.NewRouter()
	r.Use(middleware.RequestID)
	r.Use(privacySafeRecoverer(logger))
	r.Use(privacySafeLogger(logger))

	r.NotFound(func(w http.ResponseWriter, r *http.Request) {
		httpx.WriteError(w, http.StatusNotFound, "not_found", "Endpoint not found.", 0)
	})
	r.MethodNotAllowed(func(w http.ResponseWriter, r *http.Request) {
		httpx.WriteError(w, http.StatusMethodNotAllowed, "method_not_allowed", "HTTP method not allowed.", 0)
	})

	// Public health endpoints
	r.Get("/healthz", func(w http.ResponseWriter, r *http.Request) {
		if deps.SelfHosted {
			httpx.WriteJSON(w, http.StatusOK, map[string]bool{
				"ok":          true,
				"self_hosted": true,
			})
			return
		}
		httpx.WriteJSON(w, http.StatusOK, map[string]bool{"ok": true})
	})
	r.Get("/readyz", func(w http.ResponseWriter, r *http.Request) {
		ctx, cancel := context.WithTimeout(r.Context(), 2*time.Second)
		defer cancel()
		if err := deps.Store.Ping(ctx); err != nil {
			httpx.WriteJSON(w, http.StatusServiceUnavailable, map[string]any{
				"ok": false,
				"db": "down",
			})
			return
		}
		httpx.WriteJSON(w, http.StatusOK, map[string]any{
			"ok": true,
			"db": "up",
		})
	})

	billingDisabledHandler := func(w http.ResponseWriter, r *http.Request) {
		httpx.WriteError(w, http.StatusNotImplemented, "billing_disabled", "Billing is disabled on self-hosted Mailien servers.", 0)
	}

	// Public auth & Stripe webhook routes
	r.Post("/v1/auth/start", deps.Auth.HandleStart)
	r.Post("/v1/auth/verify", deps.Auth.HandleVerify)
	r.Post("/v1/auth/refresh", deps.Auth.HandleRefresh)
	if deps.Billing != nil {
		r.Post("/v1/webhooks/stripe", deps.Billing.HandleWebhook)
	} else {
		r.Post("/v1/webhooks/stripe", billingDisabledHandler)
	}

	// Authenticated routes
	r.Group(func(pr chi.Router) {
		pr.Use(deps.Auth.RequireAuth)

		pr.Post("/v1/auth/logout", deps.Auth.HandleLogout)
		pr.Get("/v1/auth/me", deps.Auth.HandleMe)

		if deps.Billing != nil {
			pr.Post("/v1/billing/checkout", deps.Billing.HandleCheckout)
			pr.Post("/v1/billing/portal", deps.Billing.HandlePortal)
		} else {
			pr.Post("/v1/billing/checkout", billingDisabledHandler)
			pr.Post("/v1/billing/portal", billingDisabledHandler)
		}

		pr.Post("/v1/ai/scam-check", deps.AI.HandleScamCheck)

		pr.Get("/v1/sync", deps.Sync.HandleGetSync)
		pr.Post("/v1/sync", deps.Sync.HandlePostSync)
		pr.Delete("/v1/sync", deps.Sync.HandleDeleteSync)
	})

	return r
}

// privacySafeLogger logs request metadata only; never reads or logs request/response
// bodies or query strings (protecting /v1/ai/scam-check and /v1/auth/* payloads).
func privacySafeLogger(logger *slog.Logger) func(http.Handler) http.Handler {
	return func(next http.Handler) http.Handler {
		return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			start := time.Now()
			ww := middleware.NewWrapResponseWriter(w, r.ProtoMajor)

			next.ServeHTTP(ww, r)

			status := ww.Status()
			if status == 0 {
				status = http.StatusOK
			}

			attrs := []any{
				"request_id", middleware.GetReqID(r.Context()),
				"method", r.Method,
				"path", r.URL.Path,
				"status", status,
				"bytes_out", ww.BytesWritten(),
				"latency_ms", time.Since(start).Milliseconds(),
			}
			if ver := r.Header.Get("X-Mailien-Version"); ver != "" {
				attrs = append(attrs, "client_version", ver)
			}
			if status >= 500 {
				logger.Error("http request", attrs...)
			} else {
				logger.Info("http request", attrs...)
			}
		})
	}
}

// privacySafeRecoverer catches panics without dumping request bodies, headers, or credentials.
func privacySafeRecoverer(logger *slog.Logger) func(http.Handler) http.Handler {
	return func(next http.Handler) http.Handler {
		return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			defer func() {
				if rec := recover(); rec != nil {
					if rec == http.ErrAbortHandler {
						panic(rec)
					}
					logger.Error("panic recovered",
						"request_id", middleware.GetReqID(r.Context()),
						"method", r.Method,
						"path", r.URL.Path,
						"panic_type", fmt.Sprintf("%T", rec),
					)
					httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Internal server error.", 0)
				}
			}()
			next.ServeHTTP(w, r)
		})
	}
}
