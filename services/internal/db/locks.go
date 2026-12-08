package db

import (
	"context"
	"fmt"

	"github.com/jackc/pgx/v5/pgxpool"
)

// Session-scoped advisory locks for lock-before-BEGIN serialization.
//
// Rationale: a serializable transaction pins its snapshot at its first
// data statement, so an advisory lock taken INSIDE the tx (the
// pg_advisory_xact_lock idiom) can grant while the tx still sees a
// stale view — a waiter that then reads a chain tip or MAX(seq) can
// compute a value a competing commit already took, despite holding the
// lock. Taking the lock at SESSION scope BEFORE BeginTx closes that
// window: the snapshot is pinned only after competing writers have
// committed. The returned release func unlocks with a detached context
// (the caller's ctx may already be done) and kills the conn on unlock
// failure, so a lock-holding session can never re-enter the pool.
//
// Two key forms are offered: AcquireSessionLock takes a raw int64 key
// (stable constants like the audit append lock); AcquireSessionLockText
// hashes a namespaced string server-side (hashtextextended) for
// per-entity keys — prefer text keys for new call sites so key domains
// cannot collide numerically.
func AcquireSessionLock(ctx context.Context, pool *pgxpool.Pool, key int64) (*pgxpool.Conn, func(), error) {
	return acquireSessionLock(ctx, pool,
		"SELECT pg_advisory_lock($1)", "SELECT pg_advisory_unlock($1)", []any{key})
}

// AcquireSessionLockText is AcquireSessionLock for namespaced string keys
// — e.g. "alloc_events:42" — hashed to the int64 advisory key space by
// pg's hashtextextended, so unrelated key domains never collide.
func AcquireSessionLockText(ctx context.Context, pool *pgxpool.Pool, key string) (*pgxpool.Conn, func(), error) {
	return acquireSessionLock(ctx, pool,
		"SELECT pg_advisory_lock(hashtextextended($1, 0))",
		"SELECT pg_advisory_unlock(hashtextextended($1, 0))", []any{key})
}

func acquireSessionLock(ctx context.Context, pool *pgxpool.Pool,
	lockSQL, unlockSQL string, args []any) (*pgxpool.Conn, func(), error) {
	conn, err := pool.Acquire(ctx)
	if err != nil {
		return nil, nil, fmt.Errorf("db: acquire conn: %w", err)
	}
	if _, err := conn.Exec(ctx, lockSQL, args...); err != nil {
		conn.Release()
		return nil, nil, fmt.Errorf("db: session advisory lock: %w", err)
	}
	release := func() {
		if _, err := conn.Exec(context.Background(), unlockSQL, args...); err != nil {
			// Unlock failed — never return a lock-holding session to the
			// pool: kill the underlying conn; Release discards dead conns.
			_ = conn.Conn().Close(context.Background())
		}
		conn.Release()
	}
	return conn, release, nil
}
