package store

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/google/uuid"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/rheckart/mailien/cloud/migrations"
)

// PostgresStore implements Store backed by PostgreSQL via pgxpool.
type PostgresStore struct {
	pool *pgxpool.Pool
}

// NewPostgresStore creates a PostgresStore using an existing connection pool.
func NewPostgresStore(pool *pgxpool.Pool) *PostgresStore {
	return &PostgresStore{pool: pool}
}

func (s *PostgresStore) Ping(ctx context.Context) error {
	return s.pool.Ping(ctx)
}

func (s *PostgresStore) Migrate(ctx context.Context) error {
	_, err := s.pool.Exec(ctx, migrations.InitSQL)
	if err != nil {
		return fmt.Errorf("run 001_init.sql: %w", err)
	}
	return nil
}

func (s *PostgresStore) CreateAuthChallenge(ctx context.Context, email string, codeHash, tokenHash []byte, expiresAt time.Time) (AuthChallenge, error) {
	var ch AuthChallenge
	err := s.pool.QueryRow(ctx, `
		INSERT INTO auth_challenges (email, code_hash, token_hash, expires_at)
		VALUES ($1, $2, $3, $4)
		RETURNING id, email::text, code_hash, token_hash, attempts, expires_at, consumed_at, created_at
	`, strings.ToLower(strings.TrimSpace(email)), codeHash, tokenHash, expiresAt).Scan(
		&ch.ID, &ch.Email, &ch.CodeHash, &ch.TokenHash, &ch.Attempts, &ch.ExpiresAt, &ch.ConsumedAt, &ch.CreatedAt,
	)
	if err != nil {
		return AuthChallenge{}, fmt.Errorf("insert auth challenge: %w", err)
	}
	return ch, nil
}

func (s *PostgresStore) VerifyAuthChallenge(
	ctx context.Context,
	challengeID *uuid.UUID,
	codeHash, tokenHash []byte,
	maxAttempts int,
	deviceID uuid.UUID,
	deviceName string,
	refreshTokenHash []byte,
	refreshExpiresAt time.Time,
	now time.Time,
) (User, Subscription, RefreshToken, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("begin tx: %w", err)
	}
	defer tx.Rollback(ctx)

	var ch AuthChallenge
	if challengeID != nil {
		err = tx.QueryRow(ctx, `
			SELECT id, email::text, code_hash, token_hash, attempts, expires_at, consumed_at, created_at
			FROM auth_challenges
			WHERE id = $1
			FOR UPDATE
		`, *challengeID).Scan(
			&ch.ID, &ch.Email, &ch.CodeHash, &ch.TokenHash, &ch.Attempts, &ch.ExpiresAt, &ch.ConsumedAt, &ch.CreatedAt,
		)
	} else if len(tokenHash) > 0 {
		err = tx.QueryRow(ctx, `
			SELECT id, email::text, code_hash, token_hash, attempts, expires_at, consumed_at, created_at
			FROM auth_challenges
			WHERE token_hash = $1
			FOR UPDATE
		`, tokenHash).Scan(
			&ch.ID, &ch.Email, &ch.CodeHash, &ch.TokenHash, &ch.Attempts, &ch.ExpiresAt, &ch.ConsumedAt, &ch.CreatedAt,
		)
	} else {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("select auth challenge: %w", err)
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
		if _, err := tx.Exec(ctx, `UPDATE auth_challenges SET attempts = attempts + 1 WHERE id = $1`, ch.ID); err != nil {
			return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("increment attempts: %w", err)
		}
		if err := tx.Commit(ctx); err != nil {
			return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("commit failed attempt: %w", err)
		}
		return User{}, Subscription{}, RefreshToken{}, ErrInvalidChallengeSecret
	}

	if _, err := tx.Exec(ctx, `UPDATE auth_challenges SET consumed_at = $2 WHERE id = $1`, ch.ID, now); err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("consume challenge: %w", err)
	}

	var user User
	err = tx.QueryRow(ctx, `
		INSERT INTO users (email)
		VALUES ($1)
		ON CONFLICT (email) DO UPDATE SET email = users.email
		RETURNING id, email::text, stripe_customer_id, created_at, deleted_at
	`, ch.Email).Scan(&user.ID, &user.Email, &user.StripeCustomerID, &user.CreatedAt, &user.DeletedAt)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("upsert user: %w", err)
	}
	if user.DeletedAt != nil {
		return User{}, Subscription{}, RefreshToken{}, ErrAccountDeleted
	}

	sub, err := getSubscriptionTx(ctx, tx, user.ID)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, err
	}

	familyID := uuid.New()
	var rt RefreshToken
	err = tx.QueryRow(ctx, `
		INSERT INTO refresh_tokens (user_id, family_id, device_id, device_name, token_hash, expires_at, last_used_at, created_at)
		VALUES ($1, $2, $3, $4, $5, $6, $7, $7)
		RETURNING id, user_id, family_id, device_id, device_name, token_hash, expires_at, revoked_at, replaced_by, last_used_at, created_at
	`, user.ID, familyID, deviceID, deviceName, refreshTokenHash, refreshExpiresAt, now).Scan(
		&rt.ID, &rt.UserID, &rt.FamilyID, &rt.DeviceID, &rt.DeviceName, &rt.TokenHash, &rt.ExpiresAt, &rt.RevokedAt, &rt.ReplacedBy, &rt.LastUsedAt, &rt.CreatedAt,
	)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("insert refresh token: %w", err)
	}

	if err := tx.Commit(ctx); err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("commit verify: %w", err)
	}
	return user, sub, rt, nil
}

func (s *PostgresStore) RotateRefreshToken(
	ctx context.Context,
	oldTokenHash []byte,
	deviceID *uuid.UUID,
	newTokenHash []byte,
	newExpiresAt time.Time,
	now time.Time,
) (User, Subscription, RefreshToken, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("begin tx: %w", err)
	}
	defer tx.Rollback(ctx)

	var oldRT RefreshToken
	err = tx.QueryRow(ctx, `
		SELECT id, user_id, family_id, device_id, device_name, token_hash, expires_at, revoked_at, replaced_by, last_used_at, created_at
		FROM refresh_tokens
		WHERE token_hash = $1
		FOR UPDATE
	`, oldTokenHash).Scan(
		&oldRT.ID, &oldRT.UserID, &oldRT.FamilyID, &oldRT.DeviceID, &oldRT.DeviceName,
		&oldRT.TokenHash, &oldRT.ExpiresAt, &oldRT.RevokedAt, &oldRT.ReplacedBy, &oldRT.LastUsedAt, &oldRT.CreatedAt,
	)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("select refresh token: %w", err)
	}

	if oldRT.RevokedAt != nil || oldRT.ReplacedBy != nil {
		if _, err := tx.Exec(ctx, `
			UPDATE refresh_tokens
			SET revoked_at = COALESCE(revoked_at, $2)
			WHERE family_id = $1
		`, oldRT.FamilyID, now); err != nil {
			return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("revoke family: %w", err)
		}
		if err := tx.Commit(ctx); err != nil {
			return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("commit family revocation: %w", err)
		}
		return User{}, Subscription{}, RefreshToken{}, ErrTokenReused
	}

	if now.After(oldRT.ExpiresAt) {
		return User{}, Subscription{}, RefreshToken{}, ErrTokenExpired
	}

	if deviceID != nil && *deviceID != uuid.Nil && oldRT.DeviceID != *deviceID {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}

	var user User
	err = tx.QueryRow(ctx, `
		SELECT id, email::text, stripe_customer_id, created_at, deleted_at
		FROM users
		WHERE id = $1
	`, oldRT.UserID).Scan(&user.ID, &user.Email, &user.StripeCustomerID, &user.CreatedAt, &user.DeletedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, Subscription{}, RefreshToken{}, ErrNotFound
	}
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("select user: %w", err)
	}
	if user.DeletedAt != nil {
		return User{}, Subscription{}, RefreshToken{}, ErrAccountDeleted
	}

	sub, err := getSubscriptionTx(ctx, tx, user.ID)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, err
	}

	var newRT RefreshToken
	err = tx.QueryRow(ctx, `
		INSERT INTO refresh_tokens (user_id, family_id, device_id, device_name, token_hash, expires_at, last_used_at, created_at)
		VALUES ($1, $2, $3, $4, $5, $6, $7, $7)
		RETURNING id, user_id, family_id, device_id, device_name, token_hash, expires_at, revoked_at, replaced_by, last_used_at, created_at
	`, oldRT.UserID, oldRT.FamilyID, oldRT.DeviceID, oldRT.DeviceName, newTokenHash, newExpiresAt, now).Scan(
		&newRT.ID, &newRT.UserID, &newRT.FamilyID, &newRT.DeviceID, &newRT.DeviceName,
		&newRT.TokenHash, &newRT.ExpiresAt, &newRT.RevokedAt, &newRT.ReplacedBy, &newRT.LastUsedAt, &newRT.CreatedAt,
	)
	if err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("insert rotated refresh token: %w", err)
	}

	if _, err := tx.Exec(ctx, `
		UPDATE refresh_tokens
		SET revoked_at = $2, replaced_by = $3, last_used_at = $2
		WHERE id = $1
	`, oldRT.ID, now, newRT.ID); err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("revoke old refresh token: %w", err)
	}

	if err := tx.Commit(ctx); err != nil {
		return User{}, Subscription{}, RefreshToken{}, fmt.Errorf("commit refresh rotation: %w", err)
	}
	return user, sub, newRT, nil
}

func (s *PostgresStore) RevokeRefreshToken(ctx context.Context, userID uuid.UUID, tokenHash []byte, allDevices bool, now time.Time) error {
	if allDevices {
		_, err := s.pool.Exec(ctx, `
			UPDATE refresh_tokens
			SET revoked_at = $2
			WHERE user_id = $1 AND revoked_at IS NULL
		`, userID, now)
		if err != nil {
			return fmt.Errorf("revoke all refresh tokens: %w", err)
		}
		return nil
	}
	if len(tokenHash) == 0 {
		return nil
	}
	_, err := s.pool.Exec(ctx, `
		UPDATE refresh_tokens
		SET revoked_at = $3
		WHERE user_id = $1 AND token_hash = $2 AND revoked_at IS NULL
	`, userID, tokenHash, now)
	if err != nil {
		return fmt.Errorf("revoke refresh token: %w", err)
	}
	return nil
}

func (s *PostgresStore) GetUserAndSubscription(ctx context.Context, userID uuid.UUID) (User, Subscription, error) {
	var user User
	err := s.pool.QueryRow(ctx, `
		SELECT id, email::text, stripe_customer_id, created_at, deleted_at
		FROM users
		WHERE id = $1
	`, userID).Scan(&user.ID, &user.Email, &user.StripeCustomerID, &user.CreatedAt, &user.DeletedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, Subscription{}, ErrNotFound
	}
	if err != nil {
		return User{}, Subscription{}, fmt.Errorf("select user: %w", err)
	}
	if user.DeletedAt != nil {
		return User{}, Subscription{}, ErrAccountDeleted
	}

	sub, err := getSubscriptionQuery(ctx, s.pool, userID)
	if err != nil {
		return User{}, Subscription{}, err
	}
	return user, sub, nil
}

func (s *PostgresStore) SetUserStripeCustomerID(ctx context.Context, userID uuid.UUID, customerID string) (string, error) {
	var stored string
	err := s.pool.QueryRow(ctx, `
		UPDATE users
		SET stripe_customer_id = $2
		WHERE id = $1 AND stripe_customer_id IS NULL
		RETURNING stripe_customer_id
	`, userID, customerID).Scan(&stored)
	if err == nil {
		return stored, nil
	}
	if !errors.Is(err, pgx.ErrNoRows) {
		return "", fmt.Errorf("set stripe customer id: %w", err)
	}

	var existing *string
	err = s.pool.QueryRow(ctx, `SELECT stripe_customer_id FROM users WHERE id = $1 AND deleted_at IS NULL`, userID).Scan(&existing)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", ErrNotFound
	}
	if err != nil {
		return "", fmt.Errorf("read existing stripe customer id: %w", err)
	}
	if existing == nil || *existing == "" {
		return "", ErrNotFound
	}
	return *existing, nil
}

func (s *PostgresStore) ApplyStripeWebhookEvent(ctx context.Context, eventID, eventType string, fn func(tx StripeTx) error) (bool, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return false, fmt.Errorf("begin webhook tx: %w", err)
	}
	defer tx.Rollback(ctx)

	tag, err := tx.Exec(ctx, `
		INSERT INTO stripe_events (event_id, event_type)
		VALUES ($1, $2)
		ON CONFLICT (event_id) DO NOTHING
	`, eventID, eventType)
	if err != nil {
		return false, fmt.Errorf("insert stripe_event: %w", err)
	}
	if tag.RowsAffected() == 0 {
		if err := tx.Commit(ctx); err != nil {
			return false, fmt.Errorf("commit duplicate stripe_event: %w", err)
		}
		return true, nil
	}

	stx := &pgStripeTx{tx: tx}
	if err := fn(stx); err != nil {
		return false, err
	}

	if err := tx.Commit(ctx); err != nil {
		return false, fmt.Errorf("commit webhook tx: %w", err)
	}
	return false, nil
}

type pgStripeTx struct {
	tx pgx.Tx
}

func (p *pgStripeTx) FindUserIDByCustomer(ctx context.Context, customerID string) (*uuid.UUID, error) {
	if customerID == "" {
		return nil, nil
	}
	var id uuid.UUID
	err := p.tx.QueryRow(ctx, `SELECT id FROM users WHERE stripe_customer_id = $1 AND deleted_at IS NULL`, customerID).Scan(&id)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("find user by customer: %w", err)
	}
	return &id, nil
}

func (p *pgStripeTx) FindUserIDBySubscription(ctx context.Context, subscriptionID string) (*uuid.UUID, error) {
	if subscriptionID == "" {
		return nil, nil
	}
	var id uuid.UUID
	err := p.tx.QueryRow(ctx, `SELECT user_id FROM subscriptions WHERE stripe_subscription_id = $1`, subscriptionID).Scan(&id)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("find user by subscription: %w", err)
	}
	return &id, nil
}

func (p *pgStripeTx) LinkCustomerToUser(ctx context.Context, userID uuid.UUID, customerID string) error {
	if customerID == "" {
		return nil
	}
	_, err := p.tx.Exec(ctx, `
		UPDATE users
		SET stripe_customer_id = COALESCE(stripe_customer_id, $2)
		WHERE id = $1 AND deleted_at IS NULL
	`, userID, customerID)
	if err != nil {
		return fmt.Errorf("link customer to user: %w", err)
	}
	return nil
}

func (p *pgStripeTx) ActivateCheckoutSubscription(ctx context.Context, userID uuid.UUID, subscriptionID, planTier, priceID string, now time.Time) error {
	if planTier == "" {
		planTier = "pro_monthly"
	}
	_, err := p.tx.Exec(ctx, `
		INSERT INTO subscriptions (user_id, stripe_subscription_id, stripe_price_id, plan_tier, status, grace_until, updated_at)
		VALUES ($1, NULLIF($2::text, ''), NULLIF($3::text, ''), $4::text, 'active', NULL, $5::timestamptz)
		ON CONFLICT (user_id) DO UPDATE
		SET stripe_subscription_id = COALESCE(NULLIF($2::text, ''), subscriptions.stripe_subscription_id),
		    stripe_price_id        = COALESCE(NULLIF($3::text, ''), subscriptions.stripe_price_id),
		    plan_tier              = CASE WHEN subscriptions.plan_tier = 'free' OR subscriptions.plan_tier = '' THEN $4::text ELSE subscriptions.plan_tier END,
		    status                 = 'active',
		    grace_until            = NULL,
		    updated_at             = $5::timestamptz
	`, userID, subscriptionID, priceID, planTier, now)
	if err != nil {
		return fmt.Errorf("activate checkout subscription: %w", err)
	}
	return nil
}

func (p *pgStripeTx) UpsertSubscription(ctx context.Context, sub Subscription) error {
	_, err := p.tx.Exec(ctx, `
		INSERT INTO subscriptions (
			user_id, stripe_subscription_id, stripe_price_id, plan_tier, status,
			current_period_start, current_period_end, cancel_at_period_end, grace_until, updated_at
		) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)
		ON CONFLICT (user_id) DO UPDATE
		SET stripe_subscription_id = COALESCE(EXCLUDED.stripe_subscription_id, subscriptions.stripe_subscription_id),
		    stripe_price_id        = COALESCE(EXCLUDED.stripe_price_id, subscriptions.stripe_price_id),
		    plan_tier              = EXCLUDED.plan_tier,
		    status                 = EXCLUDED.status,
		    current_period_start   = COALESCE(EXCLUDED.current_period_start, subscriptions.current_period_start),
		    current_period_end     = COALESCE(EXCLUDED.current_period_end, subscriptions.current_period_end),
		    cancel_at_period_end   = EXCLUDED.cancel_at_period_end,
		    grace_until            = CASE
		        WHEN EXCLUDED.status IN ('active', 'trialing', 'canceled') THEN NULL
		        WHEN EXCLUDED.status = 'past_due' THEN COALESCE(subscriptions.grace_until, EXCLUDED.grace_until)
		        ELSE EXCLUDED.grace_until
		    END,
		    updated_at             = EXCLUDED.updated_at
	`, sub.UserID, sub.StripeSubscriptionID, sub.StripePriceID, sub.PlanTier, sub.Status,
		sub.CurrentPeriodStart, sub.CurrentPeriodEnd, sub.CancelAtPeriodEnd, sub.GraceUntil, sub.UpdatedAt)
	if err != nil {
		return fmt.Errorf("upsert subscription: %w", err)
	}
	return nil
}

func (p *pgStripeTx) MarkInvoicePaid(ctx context.Context, userID uuid.UUID, subscriptionID string, periodStart, periodEnd *time.Time, now time.Time) error {
	_, err := p.tx.Exec(ctx, `
		INSERT INTO subscriptions (
			user_id, stripe_subscription_id, plan_tier, status,
			current_period_start, current_period_end, grace_until, updated_at
		) VALUES ($1, NULLIF($2::text, ''), 'pro_monthly', 'active', $3, $4, NULL, $5::timestamptz)
		ON CONFLICT (user_id) DO UPDATE
		SET stripe_subscription_id = COALESCE(NULLIF($2::text, ''), subscriptions.stripe_subscription_id),
		    status                 = 'active',
		    current_period_start   = COALESCE($3, subscriptions.current_period_start),
		    current_period_end     = COALESCE($4, subscriptions.current_period_end),
		    grace_until            = NULL,
		    updated_at             = $5::timestamptz
	`, userID, subscriptionID, periodStart, periodEnd, now)
	if err != nil {
		return fmt.Errorf("mark invoice paid: %w", err)
	}
	return nil
}

func (p *pgStripeTx) MarkPaymentFailed(ctx context.Context, userID uuid.UUID, subscriptionID string, now time.Time) error {
	_, err := p.tx.Exec(ctx, `
		INSERT INTO subscriptions (
			user_id, stripe_subscription_id, plan_tier, status, grace_until, updated_at
		) VALUES ($1, NULLIF($2::text, ''), 'pro_monthly', 'past_due', $3::timestamptz + interval '7 days', $3::timestamptz)
		ON CONFLICT (user_id) DO UPDATE
		SET stripe_subscription_id = COALESCE(NULLIF($2::text, ''), subscriptions.stripe_subscription_id),
		    status                 = 'past_due',
		    grace_until            = GREATEST(COALESCE(subscriptions.current_period_end, $3::timestamptz), $3::timestamptz) + interval '7 days',
		    updated_at             = $3::timestamptz
	`, userID, subscriptionID, now)
	if err != nil {
		return fmt.Errorf("mark payment failed: %w", err)
	}
	return nil
}

func (p *pgStripeTx) MarkSubscriptionCanceled(ctx context.Context, userID uuid.UUID, subscriptionID string, periodEnd *time.Time, now time.Time) error {
	_, err := p.tx.Exec(ctx, `
		INSERT INTO subscriptions (
			user_id, stripe_subscription_id, plan_tier, status, current_period_end, cancel_at_period_end, grace_until, updated_at
		) VALUES ($1, NULLIF($2::text, ''), 'pro_monthly', 'canceled', $3, false, NULL, $4::timestamptz)
		ON CONFLICT (user_id) DO UPDATE
		SET stripe_subscription_id = COALESCE(NULLIF($2::text, ''), subscriptions.stripe_subscription_id),
		    status                 = 'canceled',
		    current_period_end     = COALESCE($3, subscriptions.current_period_end),
		    cancel_at_period_end   = false,
		    grace_until            = NULL,
		    updated_at             = $4::timestamptz
	`, userID, subscriptionID, periodEnd, now)
	if err != nil {
		return fmt.Errorf("mark subscription canceled: %w", err)
	}
	return nil
}

func (s *PostgresStore) GetSyncMeta(ctx context.Context, userID uuid.UUID) (SyncMeta, error) {
	tx, err := s.pool.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if err != nil {
		return SyncMeta{}, fmt.Errorf("begin sync meta tx: %w", err)
	}
	defer tx.Rollback(ctx)

	var meta SyncMeta
	var snapSeq int64
	var keyVersion int16
	var snapBytes int
	err = tx.QueryRow(ctx, `
		SELECT seq, key_version, size_bytes
		FROM sync_snapshots
		WHERE user_id = $1
	`, userID).Scan(&snapSeq, &keyVersion, &snapBytes)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return SyncMeta{}, fmt.Errorf("query snapshot meta: %w", err)
	}

	var maxDeltaSeq int64
	err = tx.QueryRow(ctx, `SELECT COALESCE(MAX(seq), 0) FROM sync_deltas WHERE user_id = $1`, userID).Scan(&maxDeltaSeq)
	if err != nil {
		return SyncMeta{}, fmt.Errorf("query max delta seq: %w", err)
	}

	meta.LatestSeq = snapSeq
	if maxDeltaSeq > meta.LatestSeq {
		meta.LatestSeq = maxDeltaSeq
	}
	meta.KeyVersion = keyVersion
	meta.SnapshotBytes = snapBytes
	if meta.KeyVersion == 0 && maxDeltaSeq > 0 {
		_ = tx.QueryRow(ctx, `SELECT key_version FROM sync_deltas WHERE user_id = $1 ORDER BY seq DESC LIMIT 1`, userID).Scan(&meta.KeyVersion)
	}

	if err := tx.Commit(ctx); err != nil {
		return SyncMeta{}, fmt.Errorf("commit sync meta tx: %w", err)
	}
	return meta, nil
}

func (s *PostgresStore) GetSyncState(ctx context.Context, userID uuid.UUID, sinceSeq int64, includeSnapshot bool) (SyncState, error) {
	tx, err := s.pool.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if err != nil {
		return SyncState{}, fmt.Errorf("begin get sync tx: %w", err)
	}
	defer tx.Rollback(ctx)

	snap, err := loadSnapshotTx(ctx, tx, userID)
	if err != nil {
		return SyncState{}, err
	}

	var maxDeltaSeq int64
	if err := tx.QueryRow(ctx, `SELECT COALESCE(MAX(seq), 0) FROM sync_deltas WHERE user_id = $1`, userID).Scan(&maxDeltaSeq); err != nil {
		return SyncState{}, fmt.Errorf("max delta seq: %w", err)
	}

	state := SyncState{
		LatestSeq: maxDeltaSeq,
		Deltas:    []SyncDelta{},
	}
	if snap != nil {
		if snap.Seq > state.LatestSeq {
			state.LatestSeq = snap.Seq
		}
		state.KeyVersion = snap.KeyVersion
		state.KDFSalt = snap.KDFSalt
	}

	needSnapshot := snap != nil && (sinceSeq == 0 || includeSnapshot || snap.Seq > sinceSeq)
	deltaFloor := sinceSeq
	if needSnapshot {
		state.Snapshot = snap
		if snap.Seq > deltaFloor {
			deltaFloor = snap.Seq
		}
	}

	deltas, err := loadDeltasAfterTx(ctx, tx, userID, deltaFloor)
	if err != nil {
		return SyncState{}, err
	}
	state.Deltas = deltas
	if state.KeyVersion == 0 && len(deltas) > 0 {
		state.KeyVersion = deltas[len(deltas)-1].KeyVersion
	}

	if err := tx.Commit(ctx); err != nil {
		return SyncState{}, fmt.Errorf("commit get sync tx: %w", err)
	}
	return state, nil
}

func (s *PostgresStore) PushSync(ctx context.Context, in SyncPushInput, compactionThreshold int) (SyncPushResult, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return SyncPushResult{}, fmt.Errorf("begin push sync tx: %w", err)
	}
	defer tx.Rollback(ctx)

	// Per-user lock serializing snapshot seq allocation and optimistic concurrency checks.
	var lockedID uuid.UUID
	err = tx.QueryRow(ctx, `SELECT id FROM users WHERE id = $1 AND deleted_at IS NULL FOR UPDATE`, in.UserID).Scan(&lockedID)
	if errors.Is(err, pgx.ErrNoRows) {
		return SyncPushResult{}, ErrNotFound
	}
	if err != nil {
		return SyncPushResult{}, fmt.Errorf("lock user for sync: %w", err)
	}

	snap, err := loadSnapshotTx(ctx, tx, in.UserID)
	if err != nil {
		return SyncPushResult{}, err
	}

	var maxDeltaSeq int64
	if err := tx.QueryRow(ctx, `SELECT COALESCE(MAX(seq), 0) FROM sync_deltas WHERE user_id = $1`, in.UserID).Scan(&maxDeltaSeq); err != nil {
		return SyncPushResult{}, fmt.Errorf("query max delta seq: %w", err)
	}

	latestSeq := maxDeltaSeq
	if snap != nil && snap.Seq > latestSeq {
		latestSeq = snap.Seq
	}

	if in.BaseSeq != latestSeq {
		missedDeltas, err := loadDeltasAfterTx(ctx, tx, in.UserID, in.BaseSeq)
		if err != nil {
			return SyncPushResult{}, err
		}
		res := SyncPushResult{
			Conflict:     true,
			LatestSeq:    latestSeq,
			MissedDeltas: missedDeltas,
		}
		if snap != nil {
			res.KeyVersion = snap.KeyVersion
			res.KDFSalt = snap.KDFSalt
			if snap.Seq > in.BaseSeq {
				res.MissedSnapshot = snap
			}
		} else if len(missedDeltas) > 0 {
			res.KeyVersion = missedDeltas[len(missedDeltas)-1].KeyVersion
		}
		return res, nil
	}

	sizeBytes := len(in.Ciphertext)
	var newSeq int64
	var needsCompaction bool

	if in.Kind == "snapshot" {
		if err := tx.QueryRow(ctx, `SELECT nextval(pg_get_serial_sequence('sync_deltas', 'seq'))`).Scan(&newSeq); err != nil {
			return SyncPushResult{}, fmt.Errorf("allocate snapshot seq: %w", err)
		}
		if _, err := tx.Exec(ctx, `
			INSERT INTO sync_snapshots (user_id, seq, schema_version, key_version, kdf_salt, alg, nonce, ciphertext, size_bytes, updated_at)
			VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, now())
			ON CONFLICT (user_id) DO UPDATE
			SET seq            = EXCLUDED.seq,
			    schema_version = EXCLUDED.schema_version,
			    key_version    = EXCLUDED.key_version,
			    kdf_salt       = EXCLUDED.kdf_salt,
			    alg            = EXCLUDED.alg,
			    nonce          = EXCLUDED.nonce,
			    ciphertext     = EXCLUDED.ciphertext,
			    size_bytes     = EXCLUDED.size_bytes,
			    updated_at     = now()
		`, in.UserID, newSeq, in.SchemaVersion, in.KeyVersion, in.KDFSalt, in.Alg, in.Nonce, in.Ciphertext, sizeBytes); err != nil {
			return SyncPushResult{}, fmt.Errorf("upsert sync_snapshot: %w", err)
		}
		if _, err := tx.Exec(ctx, `DELETE FROM sync_deltas WHERE user_id = $1 AND seq <= $2`, in.UserID, newSeq); err != nil {
			return SyncPushResult{}, fmt.Errorf("prune compacted deltas: %w", err)
		}
		needsCompaction = false
	} else {
		if err := tx.QueryRow(ctx, `
			INSERT INTO sync_deltas (user_id, device_id, schema_version, key_version, alg, nonce, ciphertext, size_bytes)
			VALUES ($1, $2, $3, $4, $5, $6, $7, $8)
			RETURNING seq
		`, in.UserID, in.DeviceID, in.SchemaVersion, in.KeyVersion, in.Alg, in.Nonce, in.Ciphertext, sizeBytes).Scan(&newSeq); err != nil {
			return SyncPushResult{}, fmt.Errorf("insert sync_delta: %w", err)
		}
		var deltaCount int
		if err := tx.QueryRow(ctx, `SELECT COUNT(*) FROM sync_deltas WHERE user_id = $1`, in.UserID).Scan(&deltaCount); err != nil {
			return SyncPushResult{}, fmt.Errorf("count uncompacted deltas: %w", err)
		}
		needsCompaction = deltaCount > compactionThreshold
	}

	if err := tx.Commit(ctx); err != nil {
		return SyncPushResult{}, fmt.Errorf("commit push sync: %w", err)
	}
	return SyncPushResult{
		NewSeq:          newSeq,
		NeedsCompaction: needsCompaction,
	}, nil
}

func (s *PostgresStore) DeleteSyncVault(ctx context.Context, userID uuid.UUID) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return fmt.Errorf("begin delete vault tx: %w", err)
	}
	defer tx.Rollback(ctx)

	if _, err := tx.Exec(ctx, `DELETE FROM sync_snapshots WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete sync_snapshots: %w", err)
	}
	if _, err := tx.Exec(ctx, `DELETE FROM sync_deltas WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete sync_deltas: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return fmt.Errorf("commit delete vault tx: %w", err)
	}
	return nil
}

func (s *PostgresStore) GetAIUsageMonthly(ctx context.Context, userID uuid.UUID, periodYM string) (AIUsageMonthly, error) {
	u := AIUsageMonthly{UserID: userID, PeriodYM: periodYM}
	err := s.pool.QueryRow(ctx, `
		SELECT requests_count, input_tokens, output_tokens, estimated_cost_microusd, updated_at
		FROM ai_usage_monthly
		WHERE user_id = $1 AND period_ym = $2
	`, userID, periodYM).Scan(&u.RequestsCount, &u.InputTokens, &u.OutputTokens, &u.EstimatedCostMicroUSD, &u.UpdatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return u, nil
	}
	if err != nil {
		return AIUsageMonthly{}, fmt.Errorf("get ai usage monthly: %w", err)
	}
	return u, nil
}

func (s *PostgresStore) ReserveAIQuota(ctx context.Context, userID uuid.UUID, periodYM string, limit int) (int, error) {
	var used int
	err := s.pool.QueryRow(ctx, `
		INSERT INTO ai_usage_monthly (user_id, period_ym, requests_count, updated_at)
		VALUES ($1, $2, 1, now())
		ON CONFLICT (user_id, period_ym) DO UPDATE
		SET requests_count = ai_usage_monthly.requests_count + 1,
		    updated_at     = now()
		WHERE ai_usage_monthly.requests_count < $3
		RETURNING requests_count
	`, userID, periodYM, limit).Scan(&used)
	if errors.Is(err, pgx.ErrNoRows) {
		return 0, ErrQuotaExceeded
	}
	if err != nil {
		return 0, fmt.Errorf("reserve ai quota: %w", err)
	}
	return used, nil
}

func (s *PostgresStore) ReleaseAIQuota(ctx context.Context, userID uuid.UUID, periodYM string) error {
	_, err := s.pool.Exec(ctx, `
		UPDATE ai_usage_monthly
		SET requests_count = GREATEST(requests_count - 1, 0),
		    updated_at     = now()
		WHERE user_id = $1 AND period_ym = $2
	`, userID, periodYM)
	if err != nil {
		return fmt.Errorf("release ai quota: %w", err)
	}
	return nil
}

func (s *PostgresStore) RecordAIUsageTokens(ctx context.Context, userID uuid.UUID, periodYM string, inputTokens, outputTokens, costMicroUSD int64) error {
	_, err := s.pool.Exec(ctx, `
		UPDATE ai_usage_monthly
		SET input_tokens            = input_tokens + $3,
		    output_tokens           = output_tokens + $4,
		    estimated_cost_microusd = estimated_cost_microusd + $5,
		    updated_at              = now()
		WHERE user_id = $1 AND period_ym = $2
	`, userID, periodYM, inputTokens, outputTokens, costMicroUSD)
	if err != nil {
		return fmt.Errorf("record ai usage tokens: %w", err)
	}
	return nil
}

func (s *PostgresStore) GetCachedAIVerdict(ctx context.Context, userID uuid.UUID, fingerprint string, now time.Time) (*AIVerdict, error) {
	var raw []byte
	err := s.pool.QueryRow(ctx, `
		SELECT verdict_json
		FROM ai_verdict_cache
		WHERE user_id = $1 AND message_fingerprint = $2 AND expires_at > $3
	`, userID, fingerprint, now).Scan(&raw)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("get cached verdict: %w", err)
	}
	var v AIVerdict
	if err := json.Unmarshal(raw, &v); err != nil {
		return nil, fmt.Errorf("unmarshal cached verdict: %w", err)
	}
	if v.RedFlags == nil {
		v.RedFlags = []string{}
	}
	return &v, nil
}

func (s *PostgresStore) PutCachedAIVerdict(ctx context.Context, userID uuid.UUID, fingerprint string, verdict AIVerdict, expiresAt time.Time) error {
	if verdict.RedFlags == nil {
		verdict.RedFlags = []string{}
	}
	raw, err := json.Marshal(verdict)
	if err != nil {
		return fmt.Errorf("marshal verdict: %w", err)
	}
	_, err = s.pool.Exec(ctx, `
		INSERT INTO ai_verdict_cache (user_id, message_fingerprint, verdict_json, expires_at)
		VALUES ($1, $2, $3::jsonb, $4)
		ON CONFLICT (user_id, message_fingerprint) DO UPDATE
		SET verdict_json = EXCLUDED.verdict_json,
		    expires_at   = EXCLUDED.expires_at
	`, userID, fingerprint, raw, expiresAt)
	if err != nil {
		return fmt.Errorf("put cached verdict: %w", err)
	}
	return nil
}

func (s *PostgresStore) PurgeExpiredChallengesAndCache(ctx context.Context, now time.Time) (int64, int64, error) {
	cTag, err := s.pool.Exec(ctx, `DELETE FROM auth_challenges WHERE expires_at < $1::timestamptz - interval '1 day'`, now)
	if err != nil {
		return 0, 0, fmt.Errorf("purge auth_challenges: %w", err)
	}
	vTag, err := s.pool.Exec(ctx, `DELETE FROM ai_verdict_cache WHERE expires_at < $1::timestamptz`, now)
	if err != nil {
		return cTag.RowsAffected(), 0, fmt.Errorf("purge ai_verdict_cache: %w", err)
	}
	return cTag.RowsAffected(), vTag.RowsAffected(), nil
}

func (s *PostgresStore) PurgeOldStripeEvents(ctx context.Context, now time.Time) (int64, error) {
	tag, err := s.pool.Exec(ctx, `DELETE FROM stripe_events WHERE processed_at < $1::timestamptz - interval '90 days'`, now)
	if err != nil {
		return 0, fmt.Errorf("purge stripe_events: %w", err)
	}
	return tag.RowsAffected(), nil
}

type rowQuerier interface {
	QueryRow(ctx context.Context, sql string, args ...any) pgx.Row
}

func getSubscriptionTx(ctx context.Context, tx pgx.Tx, userID uuid.UUID) (Subscription, error) {
	return getSubscriptionQuery(ctx, tx, userID)
}

func getSubscriptionQuery(ctx context.Context, q rowQuerier, userID uuid.UUID) (Subscription, error) {
	sub := Subscription{
		UserID:   userID,
		PlanTier: "free",
		Status:   "inactive",
	}
	err := q.QueryRow(ctx, `
		SELECT stripe_subscription_id, stripe_price_id, plan_tier, status,
		       current_period_start, current_period_end, cancel_at_period_end, grace_until, updated_at
		FROM subscriptions
		WHERE user_id = $1
	`, userID).Scan(
		&sub.StripeSubscriptionID, &sub.StripePriceID, &sub.PlanTier, &sub.Status,
		&sub.CurrentPeriodStart, &sub.CurrentPeriodEnd, &sub.CancelAtPeriodEnd, &sub.GraceUntil, &sub.UpdatedAt,
	)
	if errors.Is(err, pgx.ErrNoRows) {
		return sub, nil
	}
	if err != nil {
		return Subscription{}, fmt.Errorf("select subscription: %w", err)
	}
	return sub, nil
}

func loadSnapshotTx(ctx context.Context, tx pgx.Tx, userID uuid.UUID) (*SyncSnapshot, error) {
	var snap SyncSnapshot
	err := tx.QueryRow(ctx, `
		SELECT user_id, seq, schema_version, key_version, kdf_salt, alg, nonce, ciphertext, size_bytes, updated_at
		FROM sync_snapshots
		WHERE user_id = $1
	`, userID).Scan(
		&snap.UserID, &snap.Seq, &snap.SchemaVersion, &snap.KeyVersion, &snap.KDFSalt,
		&snap.Alg, &snap.Nonce, &snap.Ciphertext, &snap.SizeBytes, &snap.UpdatedAt,
	)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("load sync_snapshot: %w", err)
	}
	return &snap, nil
}

func loadDeltasAfterTx(ctx context.Context, tx pgx.Tx, userID uuid.UUID, afterSeq int64) ([]SyncDelta, error) {
	rows, err := tx.Query(ctx, `
		SELECT seq, user_id, device_id, schema_version, key_version, alg, nonce, ciphertext, size_bytes, created_at
		FROM sync_deltas
		WHERE user_id = $1 AND seq > $2
		ORDER BY seq ASC
	`, userID, afterSeq)
	if err != nil {
		return nil, fmt.Errorf("query sync_deltas: %w", err)
	}
	defer rows.Close()

	deltas := []SyncDelta{}
	for rows.Next() {
		var d SyncDelta
		if err := rows.Scan(
			&d.Seq, &d.UserID, &d.DeviceID, &d.SchemaVersion, &d.KeyVersion,
			&d.Alg, &d.Nonce, &d.Ciphertext, &d.SizeBytes, &d.CreatedAt,
		); err != nil {
			return nil, fmt.Errorf("scan sync_delta: %w", err)
		}
		deltas = append(deltas, d)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate sync_deltas: %w", err)
	}
	return deltas, nil
}
