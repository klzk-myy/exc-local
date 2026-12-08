package cache

import (
	"context"
	"testing"
	"time"
)

// sessionScore orders session zset members by created_at — a missing or
// malformed timestamp must NOT produce a member (no fabricated ordering).
func TestSessionScore(t *testing.T) {
	ts := "2026-10-08T12:34:56.789012345Z"
	score, ok := sessionScore(map[string]string{"created_at": ts})
	want, _ := time.Parse(time.RFC3339Nano, ts)
	if !ok || score != float64(want.UnixNano()) {
		t.Fatalf("score=%v ok=%v want %v", score, ok, want.UnixNano())
	}
	if _, ok := sessionScore(map[string]string{}); ok {
		t.Fatal("missing created_at must not score")
	}
	if _, ok := sessionScore(map[string]string{"created_at": "not-a-time"}); ok {
		t.Fatal("malformed created_at must not score")
	}
}

// Every warm unit fails closed with a coded error when its dependency is
// unwired — a warm that silently succeeds on a nil redis/pool would
// record a fresh marker over an empty keyspace.
func TestWarmUnitsFailClosedOnMissingDeps(t *testing.T) {
	env := testEnv() // Now set; Redis + Pool nil
	ctx := context.Background()
	for _, u := range DefaultUnits() {
		if _, err := u.Warm(ctx, env); err == nil {
			t.Fatalf("unit %s must error with nil deps, not report success", u.Name)
		}
	}
}
