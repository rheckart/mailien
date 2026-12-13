package auth

import (
	"math"
	"sync"
	"time"
)

// SlidingWindowLimiter enforces a per-key request quota over a sliding time window.
type SlidingWindowLimiter struct {
	mu      sync.Mutex
	limit   int
	window  time.Duration
	buckets map[string][]time.Time
}

// NewSlidingWindowLimiter creates a sliding-window limiter (e.g., 5 requests per hour).
func NewSlidingWindowLimiter(limit int, window time.Duration) *SlidingWindowLimiter {
	return &SlidingWindowLimiter{
		limit:   limit,
		window:  window,
		buckets: make(map[string][]time.Time),
	}
}

// AllowPair atomically checks two keys (e.g., IP and normalized email) and records a hit
// only if both keys are under the limit.
func (l *SlidingWindowLimiter) AllowPair(keyA, keyB string, now time.Time) (allowed bool, retryAfterSec int) {
	l.mu.Lock()
	defer l.mu.Unlock()

	if len(l.buckets) > 10000 {
		l.pruneAllLocked(now)
	}

	cutoff := now.Add(-l.window)
	histA := pruneSlice(l.buckets[keyA], cutoff)
	histB := pruneSlice(l.buckets[keyB], cutoff)

	if len(histA) == 0 {
		delete(l.buckets, keyA)
	} else {
		l.buckets[keyA] = histA
	}
	if len(histB) == 0 {
		delete(l.buckets, keyB)
	} else {
		l.buckets[keyB] = histB
	}

	var maxWait time.Duration
	if keyA != "" && len(histA) >= l.limit {
		wait := histA[0].Add(l.window).Sub(now)
		if wait > maxWait {
			maxWait = wait
		}
	}
	if keyB != "" && len(histB) >= l.limit {
		wait := histB[0].Add(l.window).Sub(now)
		if wait > maxWait {
			maxWait = wait
		}
	}
	if (keyA != "" && len(histA) >= l.limit) || (keyB != "" && len(histB) >= l.limit) {
		sec := int(math.Ceil(maxWait.Seconds()))
		if sec < 1 {
			sec = 1
		}
		return false, sec
	}

	if keyA != "" {
		l.buckets[keyA] = append(histA, now)
	}
	if keyB != "" && keyB != keyA {
		l.buckets[keyB] = append(histB, now)
	}
	return true, 0
}

func (l *SlidingWindowLimiter) pruneAllLocked(now time.Time) {
	cutoff := now.Add(-l.window)
	for k, hist := range l.buckets {
		pruned := pruneSlice(hist, cutoff)
		if len(pruned) == 0 {
			delete(l.buckets, k)
		} else {
			l.buckets[k] = pruned
		}
	}
}

func pruneSlice(hist []time.Time, cutoff time.Time) []time.Time {
	idx := 0
	for idx < len(hist) && !hist[idx].After(cutoff) {
		idx++
	}
	if idx == 0 {
		return hist
	}
	if idx >= len(hist) {
		return nil
	}
	out := make([]time.Time, len(hist)-idx)
	copy(out, hist[idx:])
	return out
}
