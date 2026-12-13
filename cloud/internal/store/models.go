package store

import (
	"errors"
	"time"

	"github.com/google/uuid"
)

var (
	ErrNotFound               = errors.New("not found")
	ErrAccountDeleted         = errors.New("account deleted")
	ErrChallengeConsumed      = errors.New("challenge already consumed")
	ErrChallengeExpired       = errors.New("challenge expired")
	ErrChallengeAttempts      = errors.New("challenge max attempts exceeded")
	ErrInvalidChallengeSecret = errors.New("invalid challenge code or token")
	ErrTokenReused            = errors.New("refresh token reused")
	ErrTokenExpired           = errors.New("refresh token expired")
	ErrQuotaExceeded          = errors.New("monthly ai quota exceeded")
)

type User struct {
	ID               uuid.UUID
	Email            string
	StripeCustomerID *string
	CreatedAt        time.Time
	DeletedAt        *time.Time
}

type AuthChallenge struct {
	ID         uuid.UUID
	Email      string
	CodeHash   []byte
	TokenHash  []byte
	Attempts   int16
	ExpiresAt  time.Time
	ConsumedAt *time.Time
	CreatedAt  time.Time
}

type RefreshToken struct {
	ID         uuid.UUID
	UserID     uuid.UUID
	FamilyID   uuid.UUID
	DeviceID   uuid.UUID
	DeviceName string
	TokenHash  []byte
	ExpiresAt  time.Time
	RevokedAt  *time.Time
	ReplacedBy *uuid.UUID
	LastUsedAt time.Time
	CreatedAt  time.Time
}

type Subscription struct {
	UserID               uuid.UUID
	StripeSubscriptionID *string
	StripePriceID        *string
	PlanTier             string
	Status               string
	CurrentPeriodStart   *time.Time
	CurrentPeriodEnd     *time.Time
	CancelAtPeriodEnd    bool
	GraceUntil           *time.Time
	UpdatedAt            time.Time
}

type SyncSnapshot struct {
	UserID        uuid.UUID
	Seq           int64
	SchemaVersion int16
	KeyVersion    int16
	KDFSalt       []byte
	Alg           string
	Nonce         []byte
	Ciphertext    []byte
	SizeBytes     int
	UpdatedAt     time.Time
}

type SyncDelta struct {
	Seq           int64
	UserID        uuid.UUID
	DeviceID      uuid.UUID
	SchemaVersion int16
	KeyVersion    int16
	Alg           string
	Nonce         []byte
	Ciphertext    []byte
	SizeBytes     int
	CreatedAt     time.Time
}

type SyncState struct {
	LatestSeq  int64
	KeyVersion int16
	KDFSalt    []byte
	Snapshot   *SyncSnapshot
	Deltas     []SyncDelta
}

type SyncMeta struct {
	LatestSeq     int64
	KeyVersion    int16
	SnapshotBytes int
}

type SyncPushInput struct {
	UserID        uuid.UUID
	DeviceID      uuid.UUID
	Kind          string
	BaseSeq       int64
	SchemaVersion int16
	KeyVersion    int16
	KDFSalt       []byte
	Alg           string
	Nonce         []byte
	Ciphertext    []byte
}

type SyncPushResult struct {
	Conflict        bool
	NewSeq          int64
	NeedsCompaction bool
	LatestSeq       int64
	KeyVersion      int16
	KDFSalt         []byte
	MissedSnapshot  *SyncSnapshot
	MissedDeltas    []SyncDelta
}

type AIUsageMonthly struct {
	UserID                uuid.UUID
	PeriodYM              string
	RequestsCount         int
	InputTokens           int64
	OutputTokens          int64
	EstimatedCostMicroUSD int64
	UpdatedAt             time.Time
}

type AIVerdict struct {
	Verdict    string   `json:"verdict"`
	Confidence float64  `json:"confidence"`
	RedFlags   []string `json:"red_flags"`
	Summary    string   `json:"summary"`
	Model      string   `json:"model"`
}
