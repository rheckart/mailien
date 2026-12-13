package httpx

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"strconv"
	"strings"

	"github.com/google/uuid"
)

type ctxKey int

const (
	userIDCtxKey ctxKey = iota + 1
)

// ErrorBody matches the Section 3 JSON error envelope.
type ErrorBody struct {
	Code          string `json:"code"`
	Message       string `json:"message"`
	RetryAfterSec int    `json:"retry_after_sec,omitempty"`
}

// ErrorEnvelope wraps ErrorBody under {"error": ...}.
type ErrorEnvelope struct {
	Error ErrorBody `json:"error"`
}

var (
	ErrPayloadTooLarge = errors.New("payload too large")
	ErrInvalidJSON     = errors.New("invalid json")
)

// WithUserID attaches the authenticated user ID to the request context.
func WithUserID(ctx context.Context, userID uuid.UUID) context.Context {
	return context.WithValue(ctx, userIDCtxKey, userID)
}

// UserIDFromContext extracts the authenticated user ID from context.
func UserIDFromContext(ctx context.Context) (uuid.UUID, bool) {
	id, ok := ctx.Value(userIDCtxKey).(uuid.UUID)
	return id, ok && id != uuid.Nil
}

// WriteJSON serializes payload as UTF-8 JSON with the given HTTP status code.
func WriteJSON(w http.ResponseWriter, status int, payload any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(payload)
}

// WriteError writes the canonical Section 3 error envelope.
// When retryAfterSec > 0, it also sets the Retry-After HTTP header.
func WriteError(w http.ResponseWriter, status int, code, message string, retryAfterSec int) {
	if retryAfterSec > 0 {
		w.Header().Set("Retry-After", strconv.Itoa(retryAfterSec))
	}
	WriteJSON(w, status, ErrorEnvelope{
		Error: ErrorBody{
			Code:          code,
			Message:       message,
			RetryAfterSec: retryAfterSec,
		},
	})
}

// ReadJSONLimited reads and decodes JSON up to maxBytes, returning ErrPayloadTooLarge or ErrInvalidJSON on error.
func ReadJSONLimited(w http.ResponseWriter, r *http.Request, maxBytes int64, dst any) error {
	r.Body = http.MaxBytesReader(w, r.Body, maxBytes)
	raw, err := io.ReadAll(r.Body)
	if err != nil {
		var mbe *http.MaxBytesError
		if errors.As(err, &mbe) {
			return ErrPayloadTooLarge
		}
		return ErrInvalidJSON
	}
	if len(strings.TrimSpace(string(raw))) == 0 {
		return ErrInvalidJSON
	}
	if err := json.Unmarshal(raw, dst); err != nil {
		return ErrInvalidJSON
	}
	return nil
}

// ReadRawLimited reads raw request body bytes up to maxBytes.
func ReadRawLimited(w http.ResponseWriter, r *http.Request, maxBytes int64) ([]byte, error) {
	r.Body = http.MaxBytesReader(w, r.Body, maxBytes)
	raw, err := io.ReadAll(r.Body)
	if err != nil {
		var mbe *http.MaxBytesError
		if errors.As(err, &mbe) {
			return nil, ErrPayloadTooLarge
		}
		return nil, err
	}
	return raw, nil
}

// ClientIP extracts the client's IP address, respecting Traefik proxy headers when present.
func ClientIP(r *http.Request) string {
	if xri := strings.TrimSpace(r.Header.Get("X-Real-IP")); xri != "" {
		if ip := net.ParseIP(xri); ip != nil {
			return ip.String()
		}
	}
	if xff := strings.TrimSpace(r.Header.Get("X-Forwarded-For")); xff != "" {
		parts := strings.Split(xff, ",")
		// First non-empty valid IP in X-Forwarded-For (or single hop appended by proxy).
		for _, p := range parts {
			cand := strings.TrimSpace(p)
			if ip := net.ParseIP(cand); ip != nil {
				return ip.String()
			}
		}
	}
	host, _, err := net.SplitHostPort(strings.TrimSpace(r.RemoteAddr))
	if err == nil && host != "" {
		return host
	}
	if ip := net.ParseIP(strings.TrimSpace(r.RemoteAddr)); ip != nil {
		return ip.String()
	}
	return r.RemoteAddr
}
