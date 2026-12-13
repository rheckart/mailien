package store

import (
	"bytes"
	"context"
	"crypto/subtle"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/google/uuid"
)

// MemoryStore is an in-memory Store implementation for fast unit tests.
type MemoryStore struct {
	mu           sync.Mutex
	users        map[uuid.UUID]User
	usersByEmail map[string]uuid.UUID
	challenges   map[uuid.UUID]AuthChallenge
	refresh      map[uuid.UUID]RefreshToken
	subs         map[uuid.UUID]Subscription
	stripeEvents map[string]time.Time
	snapshots    map[uuid.UUID]SyncSnapshot
	deltas       []SyncDelta
	nextSeq      int64
	aiUsage      map[string]AIUsageMonthly
	aiCache      map[string]cachedVerdictEntry
}

type cachedVerdictEntry struct {
	verdict   AIVerdict
	expiresAt time.Time
}

// NewMemoryStore initializes a clean in-memory Store.
func NewMemoryStore() *MemoryStore {
	return &MemoryStore{
		users:        make(map[uuid.UUID]User),
		usersByEmail: make(map[string]uuid.UUID),
		challenges:   make(map[uuid.UUID]AuthChallenge),
		refresh:      make(map[uuid.UUID]RefreshToken),
		subs:         make(map[uuid.UUID]Subscription),
		stripeEvents: make(map[string]time.Time),
		snapshots:    make(map[uuid.UUID]SyncSnapshot),
		aiUsage:      make(map[string]AIUsageMonthly),
		aiCache:      make(map[string]cachedVerdictEntry),
	}
}

func (m *MemoryStore) Ping(context.Context) error    { return nil }
func (m *MemoryStore) Migrate(context.Context) error { return nil }

func (m *MemoryStore) CreateAuthChallenge(_ context.Context, email string, codeHash, tokenHash []byte, expiresAt time.Time) (AuthChallenge, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	norm := strings.ToLower(strings.TrimSpace(email))
	ch := AuthChallenge{
		ID:        uuid.New(),
		Email:     norm,
		CodeHash:  append([]byte(nil), codeHash...),
		TokenHash: append([]byte(nil), tokenHash...),
		ExpiresAt: expiresAt,
		CreatedAt: time.Now().UTC(),
	}
	m.challenges[ch.ID] = ch
	return ch, nil
}

func (m *MemoryStore) VerifyAuthChallenge(
	_ context.Context,
	challengeID *uuid.UUID,
	codeHash, tokenHash []byte,
	maxAttempts int,
	deviceID uuid.UUID,
	deviceName string,
	refreshTokenHash []byte,
	refreshExpiresAt time.Time,
	now time.Time,
) (User, Subscription, RefreshToken, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	var ch AuthChallenge
	var found bool
	if challengeID != nil {
		ch, found = m.challenges[*challengeID]
	} else if len(tokenHash) > 0 {
		for _, c := range m.challenges {
			if bytes.Equal(c.TokenHash, tokenHash) {
				ch = c
				found = true
				break
			}
		}
	}
	if !found {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if ch.ConsumedAt != nil {
		return User{}, Subscription{}, RefreshToken{}, ErrChallengeConsumed
	}
	if now.After(ch.ExpiresAt) {
		return User{}, Subscription{}, RefreshToken{}, ErrChallengeExpired
	}
	if int(ch.Attempts) >= maxAttempts {
		return User{}, Subscription{}, RefreshToken{}, ErrChallengeAttempts
	}

	matched := false
	if len(codeHash) > 0 {
		matched = subtle.ConstantTimeCompare(codeHash, ch.CodeHash) == 1
	} else if len(tokenHash) > 0 {
		matched = subtle.ConstantTimeCompare(tokenHash, ch.TokenHash) == 1
	}
	if !matched {
		ch.Attempts++
		m.challenges[ch.ID] = ch
		return User{}, Subscription{}, RefreshToken{}, ErrInvalidChallengeSecret
	}

	ch.ConsumedAt = &now
	m.challenges[ch.ID] = ch

	uid, exists := m.usersByEmail[ch.Email]
	var u User
	if !exists {
		u = User{
			ID:        uuid.New(),
			Email:     ch.Email,
			CreatedAt: now,
		}
		m.users[u.ID] = u
		m.usersByEmail[ch.Email] = u.ID
	} else {
		u = m.users[uid]
	}
	if u.DeletedAt != nil {
		return User{}, Subscription{}, RefreshToken{}, ErrAccountDeleted
	}

	sub := m.getSubLocked(u.ID)
	rt := RefreshToken{
		ID:         uuid.New(),
		UserID:     u.ID,
		FamilyID:   uuid.New(),
		DeviceID:   deviceID,
		DeviceName: deviceName,
		TokenHash:  append([]byte(nil), refreshTokenHash...),
		ExpiresAt:  refreshExpiresAt,
		LastUsedAt: now,
		CreatedAt:  now,
	}
	m.refresh[rt.ID] = rt
	return u, sub, rt, nil
}

func (m *MemoryStore) RotateRefreshToken(
	_ context.Context,
	oldTokenHash []byte,
	deviceID *uuid.UUID,
	newTokenHash []byte,
	newExpiresAt time.Time,
	now time.Time,
) (User, Subscription, RefreshToken, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	var oldRT RefreshToken
	var found bool
	for _, rt := range m.refresh {
		if bytes.Equal(rt.TokenHash, oldTokenHash) {
			oldRT = rt
			found = true
			break
		}
	}
	if !found {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if oldRT.RevokedAt != nil || oldRT.ReplacedBy != nil {
		for id, rt := range m.refresh {
			if rt.FamilyID == oldRT.FamilyID && rt.RevokedAt == nil {
				t := now
				rt.RevokedAt = &t
				m.refresh[id] = rt
			}
		}
		return User{}, Subscription{}, RefreshToken{}, ErrTokenReused
	}
	if now.After(oldRT.ExpiresAt) {
		return User{}, Subscription{}, RefreshToken{}, ErrTokenExpired
	}
	if deviceID != nil && *deviceID != uuid.Nil && oldRT.DeviceID != *deviceID {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}

	u, ok := m.users[oldRT.UserID]
	if !ok {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if u.DeletedAt != nil {
		return User{}, Subscription{}, RefreshToken{}, ErrAccountDeleted
	}
	sub := m.getSubLocked(u.ID)

	newRT := RefreshToken{
		ID:         uuid.New(),
		UserID:     oldRT.UserID,
		FamilyID:   oldRT.FamilyID,
		DeviceID:   oldRT.DeviceID,
		DeviceName: oldRT.DeviceName,
		TokenHash:  append([]byte(nil), newTokenHash...),
		ExpiresAt:  newExpiresAt,
		LastUsedAt: now,
		CreatedAt:  now,
	}
	m.refresh[newRT.ID] = newRT

	oldRT.RevokedAt = &now
	oldRT.ReplacedBy = &newRT.ID
	oldRT.LastUsedAt = now
	m.refresh[oldRT.ID] = oldRT
	return u, sub, newRT, nil
}

func (m *MemoryStore) RevokeRefreshToken(_ context.Context, userID uuid.UUID, tokenHash []byte, allDevices bool, now time.Time) error {
	m.mu.Lock()
	defer m.mu.Unlock()

	for id, rt := range m.refresh {
		if rt.UserID != userID || rt.RevokedAt != nil {
			continue
		}
		if allDevices || (len(tokenHash) > 0 && bytes.Equal(rt.TokenHash, tokenHash)) {
			t := now
			rt.RevokedAt = &t
			m.refresh[id] = rt
		}
	}
	return nil
}

func (m *MemoryStore) GetUserAndSubscription(_ context.Context, userID uuid.UUID) (User, Subscription, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	u, ok := m.users[userID]
	if !ok {
		return User{}, Subscription{}, ErrNotFound
	}
	if u.DeletedAt != nil {
		return User{}, Subscription{}, ErrAccountDeleted
	}
	return u, m.getSubLocked(userID), nil
}

func (m *MemoryStore) SetUserStripeCustomerID(_ context.Context, userID uuid.UUID, customerID string) (string, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	u, ok := m.users[userID]
	if !ok || u.DeletedAt != nil {
		return "", ErrNotFound
	}
	if u.StripeCustomerID == nil || *u.StripeCustomerID == "" {
		c := customerID
		u.StripeCustomerID = &c
		m.users[userID] = u
	}
	return *u.StripeCustomerID, nil
}

func (m *MemoryStore) ApplyStripeWebhookEvent(_ context.Context, eventID, _ string, fn func(tx StripeTx) error) (bool, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	if _, exists := m.stripeEvents[eventID]; exists {
		return true, nil
	}

	// Snapshot mutable maps to allow atomic rollback on error.
	usersSnap := make(map[uuid.UUID]User, len(m.users))
	for k, v := range m.users {
		usersSnap[k] = v
	}
	subsSnap := make(map[uuid.UUID]Subscription, len(m.subs))
	for k, v := range m.subs {
		subsSnap[k] = v
	}

	if err := fn(&memStripeTx{m: m}); err != nil {
		m.users = usersSnap
		m.subs = subsSnap
		return false, err
	}
	m.stripeEvents[eventID] = time.Now().UTC()
	return false, nil
}

type memStripeTx struct {
	m *MemoryStore
}

func (t *memStripeTx) FindUserIDByCustomer(_ context.Context, customerID string) (*uuid.UUID, error) {
	if customerID == "" {
		return nil, nil
	}
	for id, u := range t.m.users {
		if u.DeletedAt == nil && u.StripeCustomerID != nil && *u.StripeCustomerID == customerID {
			uid := id
			return &uid, nil
		}
	}
	return nil, nil
}

func (t *memStripeTx) FindUserIDBySubscription(_ context.Context, subscriptionID string) (*uuid.UUID, error) {
	if subscriptionID == "" {
		return nil, nil
	}
	for id, sub := range t.m.subs {
		if sub.StripeSubscriptionID != nil && *sub.StripeSubscriptionID == subscriptionID {
			uid := id
			return &uid, nil
		}
	}
	return nil, nil
}

func (t *memStripeTx) LinkCustomerToUser(_ context.Context, userID uuid.UUID, customerID string) error {
	if customerID == "" {
		return nil
	}
	u, ok := t.m.users[userID]
	if ok && u.DeletedAt == nil && u.StripeCustomerID == nil {
		c := customerID
		u.StripeCustomerID = &c
		t.m.users[userID] = u
	}
	return nil
}

func (t *memStripeTx) ActivateCheckoutSubscription(_ context.Context, userID uuid.UUID, subscriptionID, planTier, priceID string, now time.Time) error {
	if planTier == "" {
		planTier = "pro_monthly"
	}
	sub := t.m.getSubLocked(userID)
	if subscriptionID != "" {
		s := subscriptionID
		sub.StripeSubscriptionID = &s
	}
	if priceID != "" {
		p := priceID
		sub.StripePriceID = &p
	}
	if sub.PlanTier == "" || sub.PlanTier == "free" {
		sub.PlanTier = planTier
	}
	sub.Status = "active"
	sub.GraceUntil = nil
	sub.UpdatedAt = now
	t.m.subs[userID] = sub
	return nil
}

func (t *memStripeTx) UpsertSubscription(_ context.Context, sub Subscription) error {
	cur := t.m.getSubLocked(sub.UserID)
	if sub.StripeSubscriptionID != nil {
		cur.StripeSubscriptionID = sub.StripeSubscriptionID
	}
	if sub.StripePriceID != nil {
		cur.StripePriceID = sub.StripePriceID
	}
	cur.PlanTier = sub.PlanTier
	cur.Status = sub.Status
	if sub.CurrentPeriodStart != nil {
		cur.CurrentPeriodStart = sub.CurrentPeriodStart
	}
	if sub.CurrentPeriodEnd != nil {
		cur.CurrentPeriodEnd = sub.CurrentPeriodEnd
	}
	cur.CancelAtPeriodEnd = sub.CancelAtPeriodEnd
	switch sub.Status {
	case "active", "trialing", "canceled":
		cur.GraceUntil = nil
	case "past_due":
		if cur.GraceUntil == nil {
			cur.GraceUntil = sub.GraceUntil
		}
	default:
		cur.GraceUntil = sub.GraceUntil
	}
	cur.UpdatedAt = sub.UpdatedAt
	t.m.subs[sub.UserID] = cur
	return nil
}

func (t *memStripeTx) MarkInvoicePaid(_ context.Context, userID uuid.UUID, subscriptionID string, periodStart, periodEnd *time.Time, now time.Time) error {
	cur := t.m.getSubLocked(userID)
	if subscriptionID != "" {
		s := subscriptionID
		cur.StripeSubscriptionID = &s
	}
	if cur.PlanTier == "" || cur.PlanTier == "free" {
		cur.PlanTier = "pro_monthly"
	}
	cur.Status = "active"
	if periodStart != nil {
		cur.CurrentPeriodStart = periodStart
	}
	if periodEnd != nil {
		cur.CurrentPeriodEnd = periodEnd
	}
	cur.GraceUntil = nil
	cur.UpdatedAt = now
	t.m.subs[userID] = cur
	return nil
}

func (t *memStripeTx) MarkPaymentFailed(_ context.Context, userID uuid.UUID, subscriptionID string, now time.Time) error {
	cur := t.m.getSubLocked(userID)
	if subscriptionID != "" {
		s := subscriptionID
		cur.StripeSubscriptionID = &s
	}
	if cur.PlanTier == "" || cur.PlanTier == "free" {
		cur.PlanTier = "pro_monthly"
	}
	cur.Status = "past_due"
	base := now
	if cur.CurrentPeriodEnd != nil && cur.CurrentPeriodEnd.After(now) {
		base = *cur.CurrentPeriodEnd
	}
	g := base.Add(7 * 24 * time.Hour)
	cur.GraceUntil = &g
	cur.UpdatedAt = now
	t.m.subs[userID] = cur
	return nil
}

func (t *memStripeTx) MarkSubscriptionCanceled(_ context.Context, userID uuid.UUID, subscriptionID string, periodEnd *time.Time, now time.Time) error {
	cur := t.m.getSubLocked(userID)
	if subscriptionID != "" {
		s := subscriptionID
		cur.StripeSubscriptionID = &s
	}
	if cur.PlanTier == "" || cur.PlanTier == "free" {
		cur.PlanTier = "pro_monthly"
	}
	cur.Status = "canceled"
	if periodEnd != nil {
		cur.CurrentPeriodEnd = periodEnd
	}
	cur.CancelAtPeriodEnd = false
	cur.GraceUntil = nil
	cur.UpdatedAt = now
	t.m.subs[userID] = cur
	return nil
}

func (m *MemoryStore) GetSyncMeta(_ context.Context, userID uuid.UUID) (SyncMeta, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	var meta SyncMeta
	if snap, ok := m.snapshots[userID]; ok {
		meta.LatestSeq = snap.Seq
		meta.KeyVersion = snap.KeyVersion
		meta.SnapshotBytes = snap.SizeBytes
	}
	for _, d := range m.deltas {
		if d.UserID == userID && d.Seq > meta.LatestSeq {
			meta.LatestSeq = d.Seq
			if meta.KeyVersion == 0 {
				meta.KeyVersion = d.KeyVersion
			}
		}
	}
	return meta, nil
}

func (m *MemoryStore) GetSyncState(_ context.Context, userID uuid.UUID, sinceSeq int64, includeSnapshot bool) (SyncState, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	state := SyncState{Deltas: []SyncDelta{}}
	var snap *SyncSnapshot
	if s, ok := m.snapshots[userID]; ok {
		cp := s
		snap = &cp
		state.LatestSeq = s.Seq
		state.KeyVersion = s.KeyVersion
		state.KDFSalt = append([]byte(nil), s.KDFSalt...)
	}
	for _, d := range m.deltas {
		if d.UserID == userID && d.Seq > state.LatestSeq {
			state.LatestSeq = d.Seq
		}
	}
	needSnap := snap != nil && (sinceSeq == 0 || includeSnapshot || snap.Seq > sinceSeq)
	floor := sinceSeq
	if needSnap {
		state.Snapshot = snap
		if snap.Seq > floor {
			floor = snap.Seq
		}
	}
	for _, d := range m.deltas {
		if d.UserID == userID && d.Seq > floor {
			state.Deltas = append(state.Deltas, d)
		}
	}
	sort.Slice(state.Deltas, func(i, j int) bool { return state.Deltas[i].Seq < state.Deltas[j].Seq })
	if state.KeyVersion == 0 && len(state.Deltas) > 0 {
		state.KeyVersion = state.Deltas[len(state.Deltas)-1].KeyVersion
	}
	return state, nil
}

func (m *MemoryStore) PushSync(_ context.Context, in SyncPushInput, compactionThreshold int) (SyncPushResult, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	u, ok := m.users[in.UserID]
	if !ok || u.DeletedAt != nil {
		return SyncPushResult{}, ErrNotFound
	}

	var latestSeq int64
	snap, hasSnap := m.snapshots[in.UserID]
	if hasSnap {
		latestSeq = snap.Seq
	}
	for _, d := range m.deltas {
		if d.UserID == in.UserID && d.Seq > latestSeq {
			latestSeq = d.Seq
		}
	}

	if in.BaseSeq != latestSeq {
		missed := []SyncDelta{}
		for _, d := range m.deltas {
			if d.UserID == in.UserID && d.Seq > in.BaseSeq {
				missed = append(missed, d)
			}
		}
		sort.Slice(missed, func(i, j int) bool { return missed[i].Seq < missed[j].Seq })
		res := SyncPushResult{
			Conflict:     true,
			LatestSeq:    latestSeq,
			MissedDeltas: missed,
		}
		if hasSnap {
			res.KeyVersion = snap.KeyVersion
			res.KDFSalt = append([]byte(nil), snap.KDFSalt...)
			if snap.Seq > in.BaseSeq {
				cp := snap
				res.MissedSnapshot = &cp
			}
		} else if len(missed) > 0 {
			res.KeyVersion = missed[len(missed)-1].KeyVersion
		}
		return res, nil
	}

	m.nextSeq++
	newSeq := m.nextSeq
	now := time.Now().UTC()

	if in.Kind == "snapshot" {
		m.snapshots[in.UserID] = SyncSnapshot{
			UserID:        in.UserID,
			Seq:           newSeq,
			SchemaVersion: in.SchemaVersion,
			KeyVersion:    in.KeyVersion,
			KDFSalt:       append([]byte(nil), in.KDFSalt...),
			Alg:           in.Alg,
			Nonce:         append([]byte(nil), in.Nonce...),
			Ciphertext:    append([]byte(nil), in.Ciphertext...),
			SizeBytes:     len(in.Ciphertext),
			UpdatedAt:     now,
		}
		filtered := m.deltas[:0]
		for _, d := range m.deltas {
			if d.UserID != in.UserID || d.Seq > newSeq {
				filtered = append(filtered, d)
			}
		}
		m.deltas = filtered
		return SyncPushResult{NewSeq: newSeq, NeedsCompaction: false}, nil
	}

	m.deltas = append(m.deltas, SyncDelta{
		Seq:           newSeq,
		UserID:        in.UserID,
		DeviceID:      in.DeviceID,
		SchemaVersion: in.SchemaVersion,
		KeyVersion:    in.KeyVersion,
		Alg:           in.Alg,
		Nonce:         append([]byte(nil), in.Nonce...),
		Ciphertext:    append([]byte(nil), in.Ciphertext...),
		SizeBytes:     len(in.Ciphertext),
		CreatedAt:     now,
	})
	count := 0
	for _, d := range m.deltas {
		if d.UserID == in.UserID {
			count++
		}
	}
	return SyncPushResult{NewSeq: newSeq, NeedsCompaction: count > compactionThreshold}, nil
}

func (m *MemoryStore) DeleteSyncVault(_ context.Context, userID uuid.UUID) error {
	m.mu.Lock()
	defer m.mu.Unlock()

	delete(m.snapshots, userID)
	filtered := m.deltas[:0]
	for _, d := range m.deltas {
		if d.UserID != userID {
			filtered = append(filtered, d)
		}
	}
	m.deltas = filtered
	return nil
}

func (m *MemoryStore) GetAIUsageMonthly(_ context.Context, userID uuid.UUID, periodYM string) (AIUsageMonthly, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	key := userID.String() + ":" + periodYM
	if u, ok := m.aiUsage[key]; ok {
		return u, nil
	}
	return AIUsageMonthly{UserID: userID, PeriodYM: periodYM}, nil
}

func (m *MemoryStore) ReserveAIQuota(_ context.Context, userID uuid.UUID, periodYM string, limit int) (int, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	key := userID.String() + ":" + periodYM
	u := m.aiUsage[key]
	if u.UserID == uuid.Nil {
		u.UserID = userID
		u.PeriodYM = periodYM
	}
	if u.RequestsCount >= limit {
		return 0, ErrQuotaExceeded
	}
	u.RequestsCount++
	u.UpdatedAt = time.Now().UTC()
	m.aiUsage[key] = u
	return u.RequestsCount, nil
}

func (m *MemoryStore) ReleaseAIQuota(_ context.Context, userID uuid.UUID, periodYM string) error {
	m.mu.Lock()
	defer m.mu.Unlock()

	key := userID.String() + ":" + periodYM
	if u, ok := m.aiUsage[key]; ok && u.RequestsCount > 0 {
		u.RequestsCount--
		u.UpdatedAt = time.Now().UTC()
		m.aiUsage[key] = u
	}
	return nil
}

func (m *MemoryStore) RecordAIUsageTokens(_ context.Context, userID uuid.UUID, periodYM string, inputTokens, outputTokens, costMicroUSD int64) error {
	m.mu.Lock()
	defer m.mu.Unlock()

	key := userID.String() + ":" + periodYM
	u := m.aiUsage[key]
	u.UserID = userID
	u.PeriodYM = periodYM
	u.InputTokens += inputTokens
	u.OutputTokens += outputTokens
	u.EstimatedCostMicroUSD += costMicroUSD
	u.UpdatedAt = time.Now().UTC()
	m.aiUsage[key] = u
	return nil
}

func (m *MemoryStore) GetCachedAIVerdict(_ context.Context, userID uuid.UUID, fingerprint string, now time.Time) (*AIVerdict, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	key := userID.String() + ":" + fingerprint
	entry, ok := m.aiCache[key]
	if !ok || !entry.expiresAt.After(now) {
		return nil, nil
	}
	cp := entry.verdict
	cp.RedFlags = append([]string{}, cp.RedFlags...)
	return &cp, nil
}

func (m *MemoryStore) PutCachedAIVerdict(_ context.Context, userID uuid.UUID, fingerprint string, verdict AIVerdict, expiresAt time.Time) error {
	m.mu.Lock()
	defer m.mu.Unlock()

	if verdict.RedFlags == nil {
		verdict.RedFlags = []string{}
	}
	cp := verdict
	cp.RedFlags = append([]string{}, verdict.RedFlags...)
	m.aiCache[userID.String()+":"+fingerprint] = cachedVerdictEntry{verdict: cp, expiresAt: expiresAt}
	return nil
}

func (m *MemoryStore) PurgeExpiredChallengesAndCache(_ context.Context, now time.Time) (int64, int64, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	var chDel, cacheDel int64
	cutoff := now.Add(-24 * time.Hour)
	for id, ch := range m.challenges {
		if ch.ExpiresAt.Before(cutoff) {
			delete(m.challenges, id)
			chDel++
		}
	}
	for k, c := range m.aiCache {
		if c.expiresAt.Before(now) {
			delete(m.aiCache, k)
			cacheDel++
		}
	}
	return chDel, cacheDel, nil
}

func (m *MemoryStore) PurgeOldStripeEvents(_ context.Context, now time.Time) (int64, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	var del int64
	cutoff := now.Add(-90 * 24 * time.Hour)
	for id, ts := range m.stripeEvents {
		if ts.Before(cutoff) {
			delete(m.stripeEvents, id)
			del++
		}
	}
	return del, nil
}

// SeedUser creates a user and optional subscription in MemoryStore for tests.
func (m *MemoryStore) SeedUser(email string, sub *Subscription) User {
	m.mu.Lock()
	defer m.mu.Unlock()

	norm := strings.ToLower(strings.TrimSpace(email))
	if id, ok := m.usersByEmail[norm]; ok {
		if sub != nil {
			s := *sub
			s.UserID = id
			m.subs[id] = s
		}
		return m.users[id]
	}
	u := User{ID: uuid.New(), Email: norm, CreatedAt: time.Now().UTC()}
	m.users[u.ID] = u
	m.usersByEmail[norm] = u.ID
	if sub != nil {
		s := *sub
		s.UserID = u.ID
		m.subs[u.ID] = s
	}
	return u
}

func (m *MemoryStore) getSubLocked(userID uuid.UUID) Subscription {
	if s, ok := m.subs[userID]; ok {
		return s
	}
	return Subscription{UserID: userID, PlanTier: "free", Status: "inactive"}
}
