package sync

import (
	"encoding/base64"
	"errors"
	"log/slog"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/google/uuid"
	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
)

const (
	RequiredSyncAlg        = "xchacha20-poly1305"
	RequiredNonceLen       = 24
	RequiredKDFSaltLen     = 16
	MaxDeltaCipherBytes    = 256 * 1024
	MaxSnapshotCipherBytes = 2 * 1024 * 1024
	MaxSyncHTTPBodyBytes   = 4 * 1024 * 1024
	CompactionThreshold    = 50
)

// Service implements GET/POST/DELETE /v1/sync for encrypted state sync.
type Service struct {
	store      store.Store
	selfHosted bool
	logger     *slog.Logger
	nowFunc    func() time.Time
}

// Config configures the sync Service.
type Config struct {
	Store      store.Store
	SelfHosted bool
	Logger     *slog.Logger
	NowFunc    func() time.Time
}

// NewService constructs a sync Service.
func NewService(cfg Config) (*Service, error) {
	if cfg.Store == nil {
		return nil, errors.New("sync store is required")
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
		store:      cfg.Store,
		selfHosted: cfg.SelfHosted,
		logger:     logger,
		nowFunc:    nowFn,
	}, nil
}

type syncSnapshotDTO struct {
	Seq           int64  `json:"seq"`
	SchemaVersion int16  `json:"schema_version"`
	KeyVersion    int16  `json:"key_version"`
	Alg           string `json:"alg"`
	NonceB64      string `json:"nonce_b64"`
	CiphertextB64 string `json:"ciphertext_b64"`
	UpdatedAt     int64  `json:"updated_at"`
}

type syncDeltaDTO struct {
	Seq           int64  `json:"seq"`
	DeviceID      string `json:"device_id"`
	SchemaVersion int16  `json:"schema_version"`
	KeyVersion    int16  `json:"key_version"`
	Alg           string `json:"alg"`
	NonceB64      string `json:"nonce_b64"`
	CiphertextB64 string `json:"ciphertext_b64"`
	CreatedAt     int64  `json:"created_at"`
}

type getSyncResponse struct {
	LatestSeq  int64            `json:"latest_seq"`
	KeyVersion int16            `json:"key_version"`
	KDFSaltB64 string           `json:"kdf_salt_b64"`
	Snapshot   *syncSnapshotDTO `json:"snapshot"`
	Deltas     []syncDeltaDTO   `json:"deltas"`
}

// HandleGetSync implements GET /v1/sync?since_seq=&include_snapshot=.
func (s *Service) HandleGetSync(w http.ResponseWriter, r *http.Request) {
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
		s.logger.Error("get sync load user failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to verify subscription.", 0)
		return
	}
	if s.selfHosted {
		sub = billing.SelfHostedSubscription(userID)
	}
	if !billing.CanReadSync(sub, now) {
		httpx.WriteError(w, http.StatusPaymentRequired, "subscription_inactive", "Active Mailien Pro subscription required to read cloud sync.", 0)
		return
	}

	var sinceSeq int64
	if rawSince := strings.TrimSpace(r.URL.Query().Get("since_seq")); rawSince != "" {
		v, err := strconv.ParseInt(rawSince, 10, 64)
		if err != nil || v < 0 {
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "since_seq must be a non-negative integer.", 0)
			return
		}
		sinceSeq = v
	}

	includeSnapshot := false
	if rawInc := strings.TrimSpace(r.URL.Query().Get("include_snapshot")); rawInc != "" {
		v, err := strconv.ParseBool(rawInc)
		if err != nil {
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "include_snapshot must be a boolean.", 0)
			return
		}
		includeSnapshot = v
	}

	state, err := s.store.GetSyncState(r.Context(), userID, sinceSeq, includeSnapshot)
	if err != nil {
		s.logger.Error("get sync state failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load sync state.", 0)
		return
	}

	resp := getSyncResponse{
		LatestSeq:  state.LatestSeq,
		KeyVersion: state.KeyVersion,
		KDFSaltB64: encodeB64IfNonEmpty(state.KDFSalt),
		Snapshot:   toSnapshotDTO(state.Snapshot),
		Deltas:     toDeltaDTOs(state.Deltas),
	}
	httpx.WriteJSON(w, http.StatusOK, resp)
}

type pushSyncRequest struct {
	Kind          string `json:"kind"`
	BaseSeq       int64  `json:"base_seq"`
	SchemaVersion int16  `json:"schema_version"`
	KeyVersion    int16  `json:"key_version"`
	KDFSaltB64    string `json:"kdf_salt_b64"`
	Alg           string `json:"alg"`
	NonceB64      string `json:"nonce_b64"`
	CiphertextB64 string `json:"ciphertext_b64"`
	DeviceID      string `json:"device_id"`
}

type pushSyncResponse struct {
	NewSeq          int64 `json:"new_seq"`
	NeedsCompaction bool  `json:"needs_compaction"`
}

type syncConflictResponse struct {
	Error      httpx.ErrorBody  `json:"error"`
	LatestSeq  int64            `json:"latest_seq"`
	KeyVersion int16            `json:"key_version"`
	KDFSaltB64 string           `json:"kdf_salt_b64"`
	Snapshot   *syncSnapshotDTO `json:"snapshot,omitempty"`
	Deltas     []syncDeltaDTO   `json:"deltas"`
}

// HandlePostSync implements POST /v1/sync.
func (s *Service) HandlePostSync(w http.ResponseWriter, r *http.Request) {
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
		s.logger.Error("post sync load user failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to verify subscription.", 0)
		return
	}
	if s.selfHosted {
		sub = billing.SelfHostedSubscription(userID)
	}
	if !billing.CanWriteSync(sub, now) {
		httpx.WriteError(w, http.StatusPaymentRequired, "subscription_inactive", "Active Mailien Pro subscription required to push cloud sync updates.", 0)
		return
	}

	var req pushSyncRequest
	if err := httpx.ReadJSONLimited(w, r, MaxSyncHTTPBodyBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Sync payload exceeds maximum size.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	kind := strings.ToLower(strings.TrimSpace(req.Kind))
	if kind == "" {
		kind = "delta"
	}
	if kind != "delta" && kind != "snapshot" {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "kind must be 'delta' or 'snapshot'.", 0)
		return
	}
	if req.BaseSeq < 0 || req.SchemaVersion < 1 || req.KeyVersion < 1 {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid base_seq, schema_version, or key_version.", 0)
		return
	}
	if strings.TrimSpace(req.Alg) != RequiredSyncAlg {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_alg", "alg must be 'xchacha20-poly1305'.", 0)
		return
	}

	nonce, err := decodeB64(req.NonceB64)
	if err != nil || len(nonce) != RequiredNonceLen {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_nonce", "nonce_b64 must decode to exactly 24 bytes.", 0)
		return
	}

	ciphertext, err := decodeB64(req.CiphertextB64)
	if err != nil || len(ciphertext) == 0 {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_ciphertext", "ciphertext_b64 must be non-empty base64.", 0)
		return
	}
	if kind == "delta" && len(ciphertext) > MaxDeltaCipherBytes {
		httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Encrypted delta exceeds 256 KB limit.", 0)
		return
	}
	if kind == "snapshot" && len(ciphertext) > MaxSnapshotCipherBytes {
		httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Encrypted snapshot exceeds 2 MB limit.", 0)
		return
	}

	var kdfSalt []byte
	if strings.TrimSpace(req.KDFSaltB64) != "" {
		kdfSalt, err = decodeB64(req.KDFSaltB64)
		if err != nil {
			httpx.WriteError(w, http.StatusBadRequest, "invalid_kdf_salt", "kdf_salt_b64 must be valid base64.", 0)
			return
		}
	}
	if kind == "snapshot" && len(kdfSalt) != RequiredKDFSaltLen {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_kdf_salt", "kdf_salt_b64 must decode to 16 bytes for snapshots.", 0)
		return
	}

	deviceID := uuid.Nil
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
		deviceID = parsed
	}

	res, err := s.store.PushSync(r.Context(), store.SyncPushInput{
		UserID:        userID,
		DeviceID:      deviceID,
		Kind:          kind,
		BaseSeq:       req.BaseSeq,
		SchemaVersion: req.SchemaVersion,
		KeyVersion:    req.KeyVersion,
		KDFSalt:       kdfSalt,
		Alg:           RequiredSyncAlg,
		Nonce:         nonce,
		Ciphertext:    ciphertext,
	}, CompactionThreshold)
	if err != nil {
		if errors.Is(err, store.ErrNotFound) {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Account not active.", 0)
			return
		}
		s.logger.Error("push sync failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to save sync update.", 0)
		return
	}

	if res.Conflict {
		httpx.WriteJSON(w, http.StatusConflict, syncConflictResponse{
			Error: httpx.ErrorBody{
				Code:    "sync_conflict",
				Message: "Sync state is behind the server; merge missed updates and retry.",
			},
			LatestSeq:  res.LatestSeq,
			KeyVersion: res.KeyVersion,
			KDFSaltB64: encodeB64IfNonEmpty(res.KDFSalt),
			Snapshot:   toSnapshotDTO(res.MissedSnapshot),
			Deltas:     toDeltaDTOs(res.MissedDeltas),
		})
		return
	}

	httpx.WriteJSON(w, http.StatusOK, pushSyncResponse{
		NewSeq:          res.NewSeq,
		NeedsCompaction: res.NeedsCompaction,
	})
}

// HandleDeleteSync implements DELETE /v1/sync.
func (s *Service) HandleDeleteSync(w http.ResponseWriter, r *http.Request) {
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	if err := s.store.DeleteSyncVault(r.Context(), userID); err != nil {
		s.logger.Error("delete sync vault failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to reset sync vault.", 0)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

func toSnapshotDTO(snap *store.SyncSnapshot) *syncSnapshotDTO {
	if snap == nil {
		return nil
	}
	return &syncSnapshotDTO{
		Seq:           snap.Seq,
		SchemaVersion: snap.SchemaVersion,
		KeyVersion:    snap.KeyVersion,
		Alg:           snap.Alg,
		NonceB64:      base64.StdEncoding.EncodeToString(snap.Nonce),
		CiphertextB64: base64.StdEncoding.EncodeToString(snap.Ciphertext),
		UpdatedAt:     snap.UpdatedAt.UnixMilli(),
	}
}

func toDeltaDTOs(deltas []store.SyncDelta) []syncDeltaDTO {
	out := make([]syncDeltaDTO, 0, len(deltas))
	for _, d := range deltas {
		out = append(out, syncDeltaDTO{
			Seq:           d.Seq,
			DeviceID:      d.DeviceID.String(),
			SchemaVersion: d.SchemaVersion,
			KeyVersion:    d.KeyVersion,
			Alg:           d.Alg,
			NonceB64:      base64.StdEncoding.EncodeToString(d.Nonce),
			CiphertextB64: base64.StdEncoding.EncodeToString(d.Ciphertext),
			CreatedAt:     d.CreatedAt.UnixMilli(),
		})
	}
	return out
}

func encodeB64IfNonEmpty(b []byte) string {
	if len(b) == 0 {
		return ""
	}
	return base64.StdEncoding.EncodeToString(b)
}

func decodeB64(raw string) ([]byte, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return nil, errors.New("empty base64")
	}
	if b, err := base64.StdEncoding.DecodeString(trimmed); err == nil {
		return b, nil
	}
	return base64.RawStdEncoding.DecodeString(trimmed)
}
