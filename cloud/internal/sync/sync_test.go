package sync

import (
	"encoding/base64"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
)

func b64Bytes(n int) string {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(i + 1)
	}
	return base64.StdEncoding.EncodeToString(b)
}

func TestSyncLifecycle_ConflictCompactionAndEntitlements(t *testing.T) {
	now := time.Date(2026, 12, 13, 15, 0, 0, 0, time.UTC)
	ms := store.NewMemoryStore()
	proUser := ms.SeedUser("sync@example.com", &store.Subscription{
		PlanTier: "pro_monthly",
		Status:   "active",
	})

	svc, err := NewService(Config{
		Store:   ms,
		NowFunc: func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	devA := uuid.NewString()
	devB := uuid.NewString()
	nonce24 := b64Bytes(24)
	salt16 := b64Bytes(16)
	cipher := b64Bytes(64)

	// 1. Validation checks: invalid alg & invalid nonce length
	badBody := `{"kind":"delta","base_seq":0,"schema_version":1,"key_version":1,"alg":"aes-gcm","nonce_b64":"` + nonce24 + `","ciphertext_b64":"` + cipher + `"}`
	req := httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(badBody))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec := httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 on invalid alg, got %d", rec.Code)
	}

	badNonce := `{"kind":"delta","base_seq":0,"schema_version":1,"key_version":1,"alg":"xchacha20-poly1305","nonce_b64":"` + b64Bytes(12) + `","ciphertext_b64":"` + cipher + `"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(badNonce))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 on 12-byte nonce, got %d", rec.Code)
	}

	// Delta > 256 KB returns 413
	hugeDelta := `{"kind":"delta","base_seq":0,"schema_version":1,"key_version":1,"alg":"xchacha20-poly1305","nonce_b64":"` + nonce24 + `","ciphertext_b64":"` + b64Bytes(257*1024) + `"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(hugeDelta))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("expected 413 on >256KB delta, got %d", rec.Code)
	}

	// 2. Push initial snapshot (base_seq=0)
	snapReq := `{"kind":"snapshot","base_seq":0,"schema_version":1,"key_version":1,"kdf_salt_b64":"` + salt16 + `","alg":"xchacha20-poly1305","nonce_b64":"` + nonce24 + `","ciphertext_b64":"` + cipher + `"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(snapReq))
	req.Header.Set("X-Device-Id", devA)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("snapshot push expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
	var pushResp pushSyncResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &pushResp)
	if pushResp.NewSeq != 1 || pushResp.NeedsCompaction {
		t.Fatalf("unexpected snapshot push response: %+v", pushResp)
	}

	// 3. Push delta from device A (base_seq=1 -> new_seq=2)
	deltaReq := `{"kind":"delta","base_seq":1,"schema_version":1,"key_version":1,"alg":"xchacha20-poly1305","nonce_b64":"` + nonce24 + `","ciphertext_b64":"` + cipher + `"}`
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(deltaReq))
	req.Header.Set("X-Device-Id", devA)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("delta push expected 200, got %d: %s", rec.Code, rec.Body.String())
	}

	// 4. Stale device B pushes with base_seq=1 -> 409 Conflict with missed delta
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(deltaReq))
	req.Header.Set("X-Device-Id", devB)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusConflict {
		t.Fatalf("expected 409 conflict, got %d: %s", rec.Code, rec.Body.String())
	}
	var conflictResp syncConflictResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &conflictResp)
	if conflictResp.LatestSeq != 2 || len(conflictResp.Deltas) != 1 || conflictResp.Deltas[0].Seq != 2 {
		t.Fatalf("unexpected 409 response: %+v", conflictResp)
	}

	// 5. Push 50 more deltas (total 51 > 50) -> 51st sets needs_compaction: true
	base := int64(2)
	for i := 0; i < 50; i++ {
		body, _ := json.Marshal(map[string]any{
			"kind":           "delta",
			"base_seq":       base,
			"schema_version": 1,
			"key_version":    1,
			"alg":            "xchacha20-poly1305",
			"nonce_b64":      nonce24,
			"ciphertext_b64": cipher,
		})
		req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(string(body)))
		req.Header.Set("X-Device-Id", devA)
		req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
		rec = httptest.NewRecorder()
		svc.HandlePostSync(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("delta %d failed: %d %s", i, rec.Code, rec.Body.String())
		}
		_ = json.Unmarshal(rec.Body.Bytes(), &pushResp)
		base = pushResp.NewSeq
	}
	if !pushResp.NeedsCompaction {
		t.Fatal("expected needs_compaction=true once >50 uncompacted deltas exist")
	}

	// 6. Push compacted snapshot at base_seq=52 -> prunes deltas <= new_seq (53)
	compactSnap, _ := json.Marshal(map[string]any{
		"kind":           "snapshot",
		"base_seq":       base,
		"schema_version": 1,
		"key_version":    1,
		"kdf_salt_b64":   salt16,
		"alg":            "xchacha20-poly1305",
		"nonce_b64":      nonce24,
		"ciphertext_b64": cipher,
	})
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(string(compactSnap)))
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("compacted snapshot push failed: %d %s", rec.Code, rec.Body.String())
	}
	_ = json.Unmarshal(rec.Body.Bytes(), &pushResp)
	if pushResp.NewSeq <= base || pushResp.NeedsCompaction {
		t.Fatalf("expected monotonic new_seq > %d and needs_compaction=false, got %+v", base, pushResp)
	}

	// GET /v1/sync returns compacted snapshot and 0 pruned deltas
	req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq=0&include_snapshot=true", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleGetSync(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("GET /v1/sync failed: %d", rec.Code)
	}
	var getResp getSyncResponse
	_ = json.Unmarshal(rec.Body.Bytes(), &getResp)
	if getResp.Snapshot == nil || getResp.Snapshot.Seq != pushResp.NewSeq || len(getResp.Deltas) != 0 {
		t.Fatalf("expected compacted snapshot and empty deltas, got %+v", getResp)
	}

	// Lagging client (since_seq=2, include_snapshot=false) still receives snapshot because snapshot.seq > since_seq
	req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq=2&include_snapshot=false", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleGetSync(rec, req)
	_ = json.Unmarshal(rec.Body.Bytes(), &getResp)
	if getResp.Snapshot == nil || getResp.Snapshot.Seq != pushResp.NewSeq {
		t.Fatalf("expected snapshot when snapshot.seq > since_seq, got %+v", getResp)
	}

	// Up-to-date client (since_seq=snapshot.seq, include_snapshot=false) omits snapshot
	req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq="+strconv.FormatInt(pushResp.NewSeq, 10)+"&include_snapshot=false", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleGetSync(rec, req)
	_ = json.Unmarshal(rec.Body.Bytes(), &getResp)
	if getResp.Snapshot != nil {
		t.Fatalf("expected nil snapshot when up-to-date and include_snapshot=false, got %+v", getResp.Snapshot)
	}

	// 7. Canceled subscription within 30d -> GET allowed (200), POST blocked (402)
	canceledUser := ms.SeedUser("canceled@example.com", &store.Subscription{
		PlanTier:  "pro_monthly",
		Status:    "canceled",
		UpdatedAt: now.Add(-5 * 24 * time.Hour),
	})
	req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq=0", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), canceledUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleGetSync(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 read-only sync within 30d, got %d", rec.Code)
	}
	req = httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(deltaReq))
	req = req.WithContext(httpx.WithUserID(req.Context(), canceledUser.ID))
	rec = httptest.NewRecorder()
	svc.HandlePostSync(rec, req)
	if rec.Code != http.StatusPaymentRequired {
		t.Fatalf("expected 402 write sync when canceled, got %d", rec.Code)
	}

	// 8. DELETE /v1/sync wipes vault
	req = httptest.NewRequest(http.MethodDelete, "/v1/sync", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleDeleteSync(rec, req)
	if rec.Code != http.StatusNoContent {
		t.Fatalf("DELETE /v1/sync expected 204, got %d", rec.Code)
	}
	req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq=0", nil)
	req = req.WithContext(httpx.WithUserID(req.Context(), proUser.ID))
	rec = httptest.NewRecorder()
	svc.HandleGetSync(rec, req)
	_ = json.Unmarshal(rec.Body.Bytes(), &getResp)
	if getResp.LatestSeq != 0 || getResp.Snapshot != nil || len(getResp.Deltas) != 0 {
		t.Fatalf("expected empty vault after delete, got %+v", getResp)
	}
}

func TestSync_SelfHostedBypassesSubscription(t *testing.T) {
	now := time.Date(2026, 12, 16, 12, 0, 0, 0, time.UTC)
	ms := store.NewMemoryStore()
	freeUser := ms.SeedUser("selfhost@example.com", nil)
	expiredUser := ms.SeedUser("expired@example.com", &store.Subscription{
		PlanTier:  "pro_monthly",
		Status:    "canceled",
		UpdatedAt: now.Add(-60 * 24 * time.Hour),
	})

	svc, err := NewService(Config{
		Store:      ms,
		SelfHosted: true,
		NowFunc:    func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	devID := uuid.NewString()
	snapBody := `{"kind":"snapshot","base_seq":0,"schema_version":1,"key_version":1,"kdf_salt_b64":"` + b64Bytes(16) + `","alg":"xchacha20-poly1305","nonce_b64":"` + b64Bytes(24) + `","ciphertext_b64":"` + b64Bytes(48) + `"}`
	for _, uid := range []uuid.UUID{freeUser.ID, expiredUser.ID} {
		req := httptest.NewRequest(http.MethodPost, "/v1/sync", strings.NewReader(snapBody))
		req.Header.Set("X-Device-Id", devID)
		req = req.WithContext(httpx.WithUserID(req.Context(), uid))
		rec := httptest.NewRecorder()
		svc.HandlePostSync(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("expected 200 POST /v1/sync in self-hosted mode for user %s, got %d: %s", uid, rec.Code, rec.Body.String())
		}
		var pushed pushSyncResponse
		_ = json.Unmarshal(rec.Body.Bytes(), &pushed)

		req = httptest.NewRequest(http.MethodGet, "/v1/sync?since_seq=0&include_snapshot=true", nil)
		req = req.WithContext(httpx.WithUserID(req.Context(), uid))
		rec = httptest.NewRecorder()
		svc.HandleGetSync(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("expected 200 GET /v1/sync in self-hosted mode for user %s, got %d: %s", uid, rec.Code, rec.Body.String())
		}
		var out getSyncResponse
		_ = json.Unmarshal(rec.Body.Bytes(), &out)
		if out.LatestSeq != pushed.NewSeq || out.LatestSeq <= 0 || out.Snapshot == nil {
			t.Fatalf("expected snapshot at seq %d in self-hosted sync response, got %+v", pushed.NewSeq, out)
		}
	}
}
