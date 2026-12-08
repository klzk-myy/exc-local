// EXC_PG_TEST=1 gated integration tests for the allocation event-log
// concurrency contract (spec §5.40 retry ladder on appendEvents' per-
// allocation MAX(seq)+1).
//
// Run: EXC_PG_TEST=1 go test ./internal/fix -run PG_Allocation -v
package fix

import (
	"context"
	"sync"
	"testing"
)

// TestPG_AllocationConcurrentEvents races AppendEvent writers (plus a
// concurrent Cancel, which also appends) on one allocation_id. Every writer
// reads MAX(seq) under a SERIALIZABLE snapshot — without the whole-tx retry
// ladder the losers would surface a bare 23505; with it they must converge to
// distinct seqs.
func TestPG_AllocationConcurrentEvents(t *testing.T) {
	pool, _ := fixPGPool(t)
	ctx := context.Background()
	store := NewAllocationStore(pool)

	alloc := &Allocation{
		AllocID: "PG-RACE", TransType: AllocTransNew, Method: AllocMethodManual,
		Status: AllocStatusAccepted, SessionID: "FIX.4.4:EX->MM",
		MasterAccountID: 900, Symbol: "EURUSD", Side: '1',
		ExecQty: decV("100"), ExecRefs: []string{"E1"},
	}
	legs := []AllocationLeg{
		{LegNo: 1, AllocAccount: "901", AccountID: 901, AllocQty: decV("60"), Status: LegBooked},
		{LegNo: 2, AllocAccount: "902", AccountID: 902, AllocQty: decV("40"), Status: LegBooked},
	}
	if err := store.SaveNew(ctx, alloc, legs); err != nil {
		t.Fatalf("seed: %v", err)
	}
	base, err := store.Events(ctx, alloc.ID)
	if err != nil {
		t.Fatalf("base events: %v", err)
	}

	const writers = 8
	const perWriter = 3
	var wg sync.WaitGroup
	errs := make([]error, writers+1)
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				if err := store.AppendEvent(ctx, alloc.ID, EvPropagationFailed,
					map[string]any{"w": w, "i": i}, "fix.test"); err != nil {
					errs[w] = err
					return
				}
			}
		}(w)
	}
	// Cancel appends EvCancelled through the same MAX(seq)+1 path — it races
	// the writers above and must converge rather than surface a raw 23505.
	wg.Add(1)
	go func() {
		defer wg.Done()
		_, errs[writers] = store.Cancel(ctx, "PG-RACE", "race")
	}()
	wg.Wait()
	for w, err := range errs {
		if err != nil {
			t.Fatalf("writer %d: %v", w, err)
		}
	}

	evs, err := store.Events(ctx, alloc.ID)
	if err != nil {
		t.Fatalf("events: %v", err)
	}
	seqs := map[int]bool{}
	for _, ev := range evs {
		var s int
		switch v := ev["seq"].(type) {
		case int:
			s = v
		case int64:
			s = int(v)
		case float64:
			s = int(v)
		default:
			t.Fatalf("event missing seq: %+v", ev)
		}
		if seqs[s] {
			t.Fatalf("duplicate seq %d", s)
		}
		seqs[s] = true
	}
	if want := len(base) + writers*perWriter + 1; len(evs) != want {
		t.Fatalf("events: got %d want %d", len(evs), want)
	}
}
