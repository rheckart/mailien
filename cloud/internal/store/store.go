package store

import (
	"context"
	"time"

	"github.com/google/uuid"
)

// Store abstracts all persistence operations for Mailien Cloud.
type Store interface {
	Ping(ctx context.Context) error
	Migrate(ctx context.Context) error

	// Auth
	CreateAuthChallenge(ctx context.Context, email string, codeHash, tokenHash []byte, expiresAt time.Time) (AuthChallenge, error)
	VerifyAuthChallenge(
		ctx context.Context,
		challengeID *uuid.UUID,
		codeHash, tokenHash []byte,
		maxAttempts int,
		deviceID uuid.UUID,
		deviceName string,
		refreshTokenHash []byte,
		refreshExpiresAt time.Time,
		now time.Time,
	) (User, Subscription, RefreshToken, error)
	RotateRefreshToken(
		ctx context.Context,
		oldTokenHash []byte,
		deviceID *uuid.UUID,
		newTokenHash []byte,
		newExpiresAt time.Time,
		now time.Time,
	) (User, Subscription, RefreshToken, error)
	RevokeRefreshToken(ctx context.Context, userID uuid.UUID, tokenHash []byte, allDevices bool, now time.Time) error
	GetUserAndSubscription(ctx context.Context, userID uuid.UUID) (User, Subscription, error)

	// Billing
	SetUserStripeCustomerID(ctx context.Context, userID uuid.UUID, customerID string) (string, error)
	ApplyStripeWebhookEvent(ctx context.Context, eventID, eventType string, fn func(tx StripeTx) error) (duplicate bool, err error)

	// Sync
	GetSyncMeta(ctx context.Context, userID uuid.UUID) (SyncMeta, error)
	GetSyncState(ctx context.Context, userID uuid.UUID, sinceSeq int64, includeSnapshot bool) (SyncState, error)
	PushSync(ctx context.Context, in SyncPushInput, compactionThreshold int) (SyncPushResult, error)
	DeleteSyncVault(ctx context.Context, userID uuid.UUID) error

	// AI
	GetAIUsageMonthly(ctx context.Context, userID uuid.UUID, periodYM string) (AIUsageMonthly, error)
	ReserveAIQuota(ctx context.Context, userID uuid.UUID, periodYM string, limit int) (newUsed int, err error)
	ReleaseAIQuota(ctx context.Context, userID uuid.UUID, periodYM string) error
	RecordAIUsageTokens(ctx context.Context, userID uuid.UUID, periodYM string, inputTokens, outputTokens, costMicroUSD int64) error
	GetCachedAIVerdict(ctx context.Context, userID uuid.UUID, fingerprint string, now time.Time) (*AIVerdict, error)
	PutCachedAIVerdict(ctx context.Context, userID uuid.UUID, fingerprint string, verdict AIVerdict, expiresAt time.Time) error

	// Maintenance
	PurgeExpiredChallengesAndCache(ctx context.Context, now time.Time) (challengesDeleted, cacheDeleted int64, err error)
	PurgeOldStripeEvents(ctx context.Context, now time.Time) (deleted int64, err error)
}

// StripeTx defines the transactional billing mutations allowed inside ApplyStripeWebhookEvent.
type StripeTx interface {
	FindUserIDByCustomer(ctx context.Context, customerID string) (*uuid.UUID, error)
	FindUserIDBySubscription(ctx context.Context, subscriptionID string) (*uuid.UUID, error)
	LinkCustomerToUser(ctx context.Context, userID uuid.UUID, customerID string) error
	ActivateCheckoutSubscription(ctx context.Context, userID uuid.UUID, subscriptionID, planTier, priceID string, now time.Time) error
	UpsertSubscription(ctx context.Context, sub Subscription) error
	MarkInvoicePaid(ctx context.Context, userID uuid.UUID, subscriptionID string, periodStart, periodEnd *time.Time, now time.Time) error
	MarkPaymentFailed(ctx context.Context, userID uuid.UUID, subscriptionID string, now time.Time) error
	MarkSubscriptionCanceled(ctx context.Context, userID uuid.UUID, subscriptionID string, periodEnd *time.Time, now time.Time) error
}
