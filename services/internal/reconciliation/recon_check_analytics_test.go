package reconciliation

import (
	"context"
	"errors"
	"testing"
	"time"

	"exchange/pkg/decimal"
)

// fakeChSrc stubs the ClickHouse seam for the TRADES category's ch_* legs.
type fakeChSrc struct {
	trades []ChTrade
	pairs  []ChCandlePair
	err    error
}

func (f fakeChSrc) ChTrades(context.Context) ([]ChTrade, error) {
	return f.trades, f.err
}

func (f fakeChSrc) ChCandleChecks(context.Context, time.Time,
	int) ([]ChCandlePair, error) {
	return f.pairs, f.err
}

func chScope() Scope {
	return Scope{WalDirs: []string{"/x"}, Now: time.Now()}
}

func TestTradesChNilSourceIsInconclusive(t *testing.T) {
	r := mkReplay()
	c := TradesChecker{Src: fakeTradesSrc{}, Wal: fakeWal{replay: r}}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	var found bool
	for _, f := range fs {
		if f.Leg == "ch_source" && f.Severity == SevInconclusive {
			found = true
		}
	}
	if !found {
		t.Fatalf("nil Ch must yield ch_source inconclusive: %+v", fs)
	}
}

func TestTradesChMissingTradeNoHalt(t *testing.T) {
	r := mkReplay()
	// Old journaled trade (TsNs 0 → before any lag bound) absent from CH.
	r.trades[55] = walTrade{TradeID: 55, QtyUnits: 100000000, InstrumentID: 1}
	src := fakeTradesSrc{trades: []PgTrade{
		{ID: 55, InstrumentID: 1, Quantity: dec(t, "1"), Price: dec(t, "1.1")},
	}}
	c := TradesChecker{
		Src: src, Wal: fakeWal{replay: r},
		Ch: fakeChSrc{trades: []ChTrade{}, pairs: okPair(t)},
	}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	var leg *Finding
	for i := range fs {
		if fs[i].Leg == "wal_vs_ch" {
			leg = &fs[i]
		}
	}
	if leg == nil {
		t.Fatalf("journaled trade missing from CH must mismatch: %+v", fs)
	}
	if leg.Severity != SevMismatch || !leg.NoHalt || leg.HaltScope != "" {
		t.Fatalf("CH divergence = mismatch + no-halt (reporting plane): %+v", *leg)
	}
}

func TestTradesChLagBoundSkipsRecent(t *testing.T) {
	r := mkReplay()
	// Trade journaled inside the ingest window — ETL may still be in
	// flight, so its CH absence is not yet verdict-able.
	r.trades[55] = walTrade{TradeID: 55, QtyUnits: 100000000,
		InstrumentID: 1, TsNs: uint64(time.Now().UnixNano())}
	src := fakeTradesSrc{trades: []PgTrade{
		{ID: 55, InstrumentID: 1, Quantity: dec(t, "1"), Price: dec(t, "1.1")},
	}}
	c := TradesChecker{
		Src: src, Wal: fakeWal{replay: r},
		Ch: fakeChSrc{trades: []ChTrade{}, pairs: okPair(t)},
	}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range fs {
		if f.Leg == "wal_vs_ch" {
			t.Fatalf("in-flight trade inside lag bound must not flag: %+v", f)
		}
	}
}

func TestTradesChPhantomRow(t *testing.T) {
	r := mkReplay() // no journaled trades
	c := TradesChecker{
		Src: fakeTradesSrc{}, Wal: fakeWal{replay: r},
		Ch: fakeChSrc{
			trades: []ChTrade{{ID: 77, InstrumentID: 1, Symbol: "EUR/USD",
				Quantity: dec(t, "2")}},
			pairs: okPair(t),
		},
	}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	var leg *Finding
	for i := range fs {
		if fs[i].Leg == "ch_vs_wal" {
			leg = &fs[i]
		}
	}
	if leg == nil || leg.Severity != SevMismatch || !leg.NoHalt {
		t.Fatalf("CH row with no journal record must mismatch+no-halt: %+v", fs)
	}
}

func okPair(t *testing.T) []ChCandlePair {
	b := &ChBucket{
		Volume: dec(t, "5"), TradeCount: 3,
		High: dec(t, "1.2"), Low: dec(t, "1.1"),
	}
	return []ChCandlePair{{
		Symbol: "EUR/USD", Bucket: time.Now().Add(-time.Hour).Truncate(time.Minute),
		Trades: b, Candle: b,
	}}
}

func TestTradesChCandleDivergence(t *testing.T) {
	r := mkReplay()
	c := TradesChecker{
		Src: fakeTradesSrc{}, Wal: fakeWal{replay: r},
		Ch: fakeChSrc{pairs: []ChCandlePair{
			{ // divergent volume
				Symbol: "EUR/USD",
				Bucket: time.Now().Add(-time.Hour).Truncate(time.Minute),
				Trades: &ChBucket{Volume: dec(t, "5"), TradeCount: 3,
					High: dec(t, "1.2"), Low: dec(t, "1.1")},
				Candle: &ChBucket{Volume: dec(t, "4"), TradeCount: 3,
					High: dec(t, "1.2"), Low: dec(t, "1.1")},
			},
			{ // candle missing entirely
				Symbol: "GBP/USD",
				Bucket: time.Now().Add(-2 * time.Hour).Truncate(time.Minute),
				Trades: &ChBucket{Volume: dec(t, "2"), TradeCount: 1,
					High: dec(t, "1.3"), Low: dec(t, "1.3")},
				Candle: nil,
			},
			{ // empty candle + empty trades side — agreement, not
			  // divergence (engine emits zero bars on tick-only minutes)
				Symbol: "USD/JPY",
				Bucket: time.Now().Add(-3 * time.Hour).Truncate(time.Minute),
				Trades: nil,
				Candle: &ChBucket{Volume: decimal.Zero, TradeCount: 0},
			},
		}},
	}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	var n int
	for _, f := range fs {
		if f.Leg == "ch_ohlcv" {
			n++
			if f.Severity != SevMismatch || !f.NoHalt {
				t.Fatalf("candle divergence = mismatch + no-halt: %+v", f)
			}
		}
	}
	if n != 2 {
		t.Fatalf("want 2 ch_ohlcv findings (divergent + missing): %+v", fs)
	}
}

func TestTradesChQueryErrorIsInconclusive(t *testing.T) {
	r := mkReplay()
	c := TradesChecker{
		Src: fakeTradesSrc{}, Wal: fakeWal{replay: r},
		Ch: fakeChSrc{err: errors.New("clickhouse unreachable")},
	}
	fs, err := c.Run(context.Background(), chScope())
	if err != nil {
		t.Fatal(err)
	}
	var n int
	for _, f := range fs {
		if f.Severity == SevInconclusive {
			n++
		}
	}
	if n == 0 {
		t.Fatalf("CH query failure must be inconclusive, never clean: %+v", fs)
	}
}

// An all-NoHalt mismatch set must NOT collapse into a GLOBAL halt —
// reporting-plane divergence pages but never suspends trading.
func TestEngineHaltPlanSkipsNoHalt(t *testing.T) {
	e := newTestEngine(t, []Checker{}, &reconFakeStore{}, nil, nil)

	all := []Finding{
		AmountFinding(CatTrades, "trade:1", "wal_vs_ch",
			decimal.NewFromInt(1), decimal.Zero, UnitQty).WithNoHalt(),
		AmountFinding(CatTrades, "trade:2", "ch_vs_wal",
			decimal.Zero, decimal.NewFromInt(1), UnitQty).WithNoHalt(),
	}
	if plan := e.haltPlan(all); len(plan) != 0 {
		t.Fatalf("no-halt-only mismatches must yield empty plan: %+v", plan)
	}

	mixed := append(all, AmountFinding(CatOrders, "order:9", "wal_vs_pg",
		decimal.NewFromInt(1), decimal.Zero, UnitQty).
		WithHalt("INSTRUMENT", "EUR/USD"))
	plan := e.haltPlan(mixed)
	if len(plan) != 1 || plan[0] != [2]string{"INSTRUMENT", "EUR/USD"} {
		t.Fatalf("only the halt-seeking finding may suspend: %+v", plan)
	}
}
