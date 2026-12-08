package audit

import (
	"context"
	"os"
	"sync"
	"testing"
	"time"

	"exchange/internal/db"
)

// Integration test against the dev database. Skips when Postgres is
// unreachable so `go test ./...` stays hermetic off the dev box. Override
// the target with EXC_TEST_DSN.
const defaultTestDSN = "postgres://exchange:exchange_dev@127.0.0.1:5433/exchange?sslmode=disable"

const itestTable = "audit_chain_itest"

func TestAuditChainIntegration(t *testing.T) {
	dsn := os.Getenv("EXC_TEST_DSN")
	if dsn == "" {
		dsn = defaultTestDSN
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	pool, err := db.NewPool(ctx, dsn, 4)
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}
	// Registered FIRST so t.Cleanup LIFO ordering closes the pool LAST —
	// the data cleanup below still has a live pool.
	t.Cleanup(func() { pool.Close() })
	pingCtx, pingCancel := context.WithTimeout(ctx, 3*time.Second)
	err = pool.Ping(pingCtx)
	pingCancel()
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}

	// Pre-clean the whole chain: leftover rows from earlier suite packages
	// (e.g. manual_liquidations appended with opaque position payloads by
	// internal/api integration tests) cannot be re-fingerprinted without a
	// PayloadProvider, so the fresh-chain verify below would report them as
	// violations. The scratch DB is disposable and this test requires a
	// genesis-aligned chain, so wipe rather than scope.
	if _, err := pool.Exec(ctx, `DELETE FROM audit_hash_chain`); err != nil {
		t.Fatalf("pre-clean: %v", err)
	}
	var preCount int64
	if err := pool.QueryRow(ctx, `SELECT count(*) FROM audit_hash_chain`).Scan(&preCount); err != nil {
		t.Fatalf("count: %v", err)
	}

	rid1, rid2, rid3 := int64(1), int64(2), int64(3)
	var lastSeq int64
	for i, rid := range []*int64{&rid1, &rid2, &rid3, nil} {
		e, err := AppendAuto(ctx, pool, itestTable, rid, "INSERT", nil)
		if err != nil {
			t.Fatalf("append %d: %v", i, err)
		}
		if e.PayloadHash == "" || e.PrevHash == "" || e.SequenceNum == 0 {
			t.Fatalf("append %d returned incomplete entry %+v", i, e)
		}
		lastSeq = e.SequenceNum
	}
	t.Logf("inserted %d chain rows (last seq=%d)", 4, lastSeq)
	t.Cleanup(func() {
		cleanupCtx, c := context.WithTimeout(context.Background(), 10*time.Second)
		defer c()
		if _, err := pool.Exec(cleanupCtx, `DELETE FROM audit_hash_chain WHERE table_name = $1`, itestTable); err != nil {
			t.Logf("cleanup delete failed: %v", err)
		}
		// Restore the merkle anchor for today over the remaining rows.
		if _, _, err := ComputeMerkleRoot(cleanupCtx, pool, time.Now().UTC()); err != nil {
			t.Logf("cleanup merkle recompute failed: %v", err)
		}
	})

	// Whole-chain verify must be clean before tampering.
	rep, err := VerifyThrough(ctx, pool, time.Now().UTC().AddDate(0, 0, 1), nil)
	if err != nil {
		t.Fatalf("verify: %v", err)
	}
	if !rep.OK() {
		t.Fatalf("fresh chain reported violations: %+v", rep.Violations)
	}

	// Tamper with the middle row's record_id — the DoD case.
	target := preCount + 2
	if _, err := pool.Exec(ctx,
		`UPDATE audit_hash_chain SET record_id = record_id + 1 WHERE sequence_num = $1`,
		target); err != nil {
		t.Fatalf("tamper: %v", err)
	}
	rep, err = VerifyThrough(ctx, pool, time.Now().UTC().AddDate(0, 0, 1), nil)
	if err != nil {
		t.Fatalf("verify after tamper: %v", err)
	}
	if rep.OK() {
		t.Fatal("tampered record_id not detected")
	}
	if !hasViolationOn(rep, target, "payload_hash") {
		t.Fatalf("expected payload_hash violation at seq=%d, got %+v", target, rep.Violations)
	}
	t.Logf("tamper detected: %+v", rep.Violations)

	// Restore the row, confirm clean again, then delete test rows.
	if _, err := pool.Exec(ctx,
		`UPDATE audit_hash_chain SET record_id = record_id - 1 WHERE sequence_num = $1`,
		target); err != nil {
		t.Fatalf("restore: %v", err)
	}
	rep, err = VerifyThrough(ctx, pool, time.Now().UTC().AddDate(0, 0, 1), nil)
	if err != nil {
		t.Fatalf("verify after restore: %v", err)
	}
	if !rep.OK() {
		t.Fatalf("restored chain reported violations: %+v", rep.Violations)
	}

	if _, err := pool.Exec(ctx, `DELETE FROM audit_hash_chain WHERE table_name = $1`, itestTable); err != nil {
		t.Fatalf("delete test rows: %v", err)
	}

	// Daily Merkle root over today's (now test-row-free) rows stores fine.
	root, n, err := ComputeMerkleRoot(ctx, pool, time.Now().UTC())
	if err != nil {
		t.Fatalf("compute merkle: %v", err)
	}
	if len(root) != 64 {
		t.Fatalf("root %q not 64 hex chars", root)
	}
	stored, found, err := StoredMerkleRoot(ctx, pool, time.Now().UTC())
	if err != nil || !found || stored != root {
		t.Fatalf("stored root mismatch: stored=%q found=%v err=%v computed=%q", stored, found, err, root)
	}
	t.Logf("merkle root for today: rows=%d root=%s", n, root)

	// Post-cleanup chain must verify clean end-to-end.
	rep, err = VerifyThrough(ctx, pool, time.Now().UTC().AddDate(0, 0, 1), nil)
	if err != nil {
		t.Fatalf("final verify: %v", err)
	}
	if !rep.OK() {
		t.Fatalf("post-cleanup chain violations: %+v", rep.Violations)
	}
}

// Regression for the stale-snapshot race: a transaction-scoped advisory
// lock acquired inside a SERIALIZABLE tx grants AFTER the snapshot is
// pinned, so a waiter could read a stale chain tip, compute a duplicate
// sequence_num and burn the retry budget on 23505s
// (TRANSACTION_CONFLICT_RETRY_EXHAUSTED). AppendAuto now holds the
// session-scoped append lock from before BEGIN, so concurrent appenders
// serialize deterministically and every append succeeds first attempt.
func TestAppendAutoConcurrent(t *testing.T) {
	dsn := os.Getenv("EXC_TEST_DSN")
	if dsn == "" {
		dsn = defaultTestDSN
	}
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()

	pool, err := db.NewPool(ctx, dsn, 4)
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}
	t.Cleanup(func() { pool.Close() })
	pingCtx, pingCancel := context.WithTimeout(ctx, 3*time.Second)
	err = pool.Ping(pingCtx)
	pingCancel()
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}

	const concTable = "audit_chain_conc_itest"
	const workers, perWorker = 16, 3

	var wg sync.WaitGroup
	errs := make(chan error, workers*perWorker)
	seqs := make(chan int64, workers*perWorker)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWorker; i++ {
				rid := int64(w*perWorker + i + 1)
				e, err := AppendAuto(ctx, pool, concTable, &rid, "INSERT", nil)
				if err != nil {
					errs <- err
					return
				}
				seqs <- e.SequenceNum
			}
		}(w)
	}
	wg.Wait()
	close(errs)
	close(seqs)

	for err := range errs {
		t.Fatalf("concurrent append failed: %v", err)
	}
	seen := map[int64]bool{}
	var n int
	for s := range seqs {
		if seen[s] {
			t.Fatalf("duplicate sequence_num %d across concurrent appends", s)
		}
		seen[s] = true
		n++
	}
	if n != workers*perWorker {
		t.Fatalf("expected %d appends, got %d", workers*perWorker, n)
	}
	t.Logf("%d concurrent appends committed, sequence_nums all distinct", n)

	// Chain linkage: each test row's prev_hash must equal ChainHash of
	// its actual seq-1 predecessor (which may be a foreign table's row —
	// sequence space is global across tables). Genesis-relative first row
	// is excluded by the join.
	rows, err := pool.Query(ctx, `
		SELECT c.sequence_num, c.prev_hash, p.payload_hash, p.prev_hash
		  FROM audit_hash_chain c
		  JOIN audit_hash_chain p ON p.sequence_num = c.sequence_num - 1
		 WHERE c.table_name = $1
		 ORDER BY c.sequence_num`, concTable)
	if err != nil {
		t.Fatalf("linkage query: %v", err)
	}
	var total int
	for rows.Next() {
		var seq int64
		var prevHash, predPayload, predPrev string
		if err := rows.Scan(&seq, &prevHash, &predPayload, &predPrev); err != nil {
			t.Fatalf("scan linkage: %v", err)
		}
		total++
		if want := ChainHash(predPayload, predPrev); prevHash != want {
			t.Fatalf("seq=%d prev_hash does not link to seq-1 predecessor", seq)
		}
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		t.Fatalf("linkage rows: %v", err)
	}
	if total < workers*perWorker-2 {
		t.Fatalf("only %d of %d test rows had verifiable predecessors", total, workers*perWorker)
	}

	t.Cleanup(func() {
		cleanupCtx, c := context.WithTimeout(context.Background(), 10*time.Second)
		defer c()
		if _, err := pool.Exec(cleanupCtx,
			`DELETE FROM audit_hash_chain WHERE table_name = $1`, concTable); err != nil {
			t.Logf("cleanup delete failed: %v", err)
		}
		if _, _, err := ComputeMerkleRoot(cleanupCtx, pool, time.Now().UTC()); err != nil {
			t.Logf("cleanup merkle recompute failed: %v", err)
		}
	})
}

// Deterministic check of the lock-before-snapshot contract:
// AcquireAppendConn must hold the advisory lock at SESSION scope — i.e.
// observable to other sessions even with no transaction open — and
// release() must drop it. The stale-snapshot race this guards against
// is timing-dependent, so concurrency tests alone can miss it; this
// asserts the mechanism directly.
func TestAcquireAppendConn_SessionLock(t *testing.T) {
	dsn := os.Getenv("EXC_TEST_DSN")
	if dsn == "" {
		dsn = defaultTestDSN
	}
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()

	pool, err := db.NewPool(ctx, dsn, 2)
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}
	t.Cleanup(func() { pool.Close() })
	pingCtx, pingCancel := context.WithTimeout(ctx, 3*time.Second)
	err = pool.Ping(pingCtx)
	pingCancel()
	if err != nil {
		t.Skipf("postgres unreachable (%v) — skipping integration test", err)
	}

	probe, err := pool.Acquire(ctx)
	if err != nil {
		t.Fatalf("probe acquire: %v", err)
	}
	defer probe.Release()

	tryLock := func() bool {
		var got bool
		if err := probe.QueryRow(ctx,
			"SELECT pg_try_advisory_lock($1)", appendLockKey).Scan(&got); err != nil {
			t.Fatalf("try lock probe: %v", err)
		}
		return got
	}

	_, release, err := AcquireAppendConn(ctx, pool)
	if err != nil {
		t.Fatalf("acquire: %v", err)
	}
	if got := tryLock(); got {
		// Probe won the lock — the holder's lock is NOT session-scoped.
		// Drop the probe's grab before failing so the lock cannot leak
		// back into the pool on this session.
		_, _ = probe.Exec(ctx, "SELECT pg_advisory_unlock($1)", appendLockKey)
		release()
		t.Fatal("append lock not held at session scope while AcquireAppendConn held")
	}
	release()
	if got := tryLock(); !got {
		t.Fatal("append lock still held after release()")
	}
	if _, err := probe.Exec(ctx, "SELECT pg_advisory_unlock($1)", appendLockKey); err != nil {
		t.Fatalf("probe unlock: %v", err)
	}
}
