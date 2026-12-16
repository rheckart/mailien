package billing

import (
	"time"

	"github.com/google/uuid"
	"github.com/rheckart/mailien/cloud/internal/store"
)

const readOnlyGraceAfterCancel = 30 * 24 * time.Hour

// SelfHostedSubscription returns the synthetic active subscription used in self-hosted mode.
func SelfHostedSubscription(userID uuid.UUID) store.Subscription {
	return store.Subscription{
		UserID:   userID,
		PlanTier: "self_hosted",
		Status:   "active",
	}
}

// CanUseAI returns true when the subscription entitles the user to Managed AI Scam Shield.
// Matches Section 5.5: active, trialing, or past_due within the 7-day grace window.
func CanUseAI(sub store.Subscription, now time.Time) bool {
	switch sub.Status {
	case "active", "trialing":
		return true
	case "past_due":
		return sub.GraceUntil != nil && now.Before(*sub.GraceUntil)
	default:
		return false
	}
}

// CanWriteSync returns true when the subscription entitles the user to push encrypted sync state.
// Matches Section 5.5: same entitlement window as AI checks.
func CanWriteSync(sub store.Subscription, now time.Time) bool {
	return CanUseAI(sub, now)
}

// CanReadSync returns true when the user can read encrypted sync state.
// Matches Section 5.5: active/trialing/grace, plus a 30-day read-only window after
// cancellation, unpaid status, or past_due grace expiry.
func CanReadSync(sub store.Subscription, now time.Time) bool {
	if CanWriteSync(sub, now) {
		return true
	}
	switch sub.Status {
	case "canceled", "unpaid", "past_due":
		anchor := latestTimestamp(sub.GraceUntil, sub.CurrentPeriodEnd, &sub.UpdatedAt)
		if anchor.IsZero() {
			return false
		}
		return now.Before(anchor.Add(readOnlyGraceAfterCancel))
	default:
		return false
	}
}

func latestTimestamp(ts ...*time.Time) time.Time {
	var best time.Time
	for _, t := range ts {
		if t != nil && !t.IsZero() && t.After(best) {
			best = *t
		}
	}
	return best
}
