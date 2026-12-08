// Pure-unit coverage for Task 16.3.21 — the DB-free seams of runner.go:
// template-config parsing, schedule arithmetic, the rebalance drift
// computation and the BBO spread gate. The store/Postgres paths live in
// integration_test.go (EXC_PG_TEST=1).
package strategies

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"testing"
	"time"

	"exchange/internal/funding"
	"exchange/internal/marketapi"
	"exchange/internal/orders"
	"exchange/pkg/decimal"
	excerrors "exchange/pkg/errors"
)

// ---- fakes (interface seams only — no store) -------------------------------

type stubBalances struct {
	rows []funding.BalanceRow
	err  error
}

func (s stubBalances) BalancesFor(context.Context, int64) ([]funding.BalanceRow, error) {
	return s.rows, s.err
}

type stubUSD struct {
	rates map[string]decimal.Decimal // ccy → USD per unit
	err   error
}

func (s stubUSD) ToUSD(_ context.Context, ccy string, amt decimal.Decimal) (decimal.Decimal, error) {
	if s.err != nil {
		return decimal.Zero, s.err
	}
	r, ok := s.rates[ccy]
	if !ok {
		return decimal.Zero, fmt.Errorf("no USD rate for %s", ccy)
	}
	return amt.Mul(r), nil
}

type stubBook struct {
	snap *marketapi.BookSnapshot
	err  error
}

func (b stubBook) Snapshot(context.Context, string, int) (*marketapi.BookSnapshot, error) {
	return b.snap, b.err
}

func bbo(bid, ask string) *marketapi.BookSnapshot {
	return &marketapi.BookSnapshot{
		Symbol: "EURUSD",
		Bids:   []marketapi.BookLevel{{Price: bid, Quantity: "1"}},
		Asks:   []marketapi.BookLevel{{Price: ask, Quantity: "1"}},
	}
}

func dec(s string) decimal.Decimal { return decimal.MustFromString(s) }

// ---- parseTemplateConfig ---------------------------------------------------

func TestParseTemplateConfig(t *testing.T) {
	in, err := parseTemplateConfig("REBALANCE", json.RawMessage(
		`{"label":"core-book","targets":{"EUR":"0.5","USD":"0.5"},"drift_band_pct":"2"}`))
	if err != nil {
		t.Fatalf("valid config rejected: %v", err)
	}
	if in.Kind != "REBALANCE" {
		t.Fatalf("kind not stamped: %q", in.Kind)
	}
	if in.Label != "core-book" || in.Targets["EUR"] != "0.5" || in.DriftBandPct != "2" {
		t.Fatalf("fields not decoded: %+v", in)
	}
	// Unknown fields are rejected — a typo'd config must never silently
	// instantiate.
	if _, err := parseTemplateConfig("REBALANCE",
		json.RawMessage(`{"label":"x","bogus_field":1}`)); err == nil {
		t.Fatal("unknown config field accepted")
	}
	var e *excerrors.Error
	_, err = parseTemplateConfig("REBALANCE", json.RawMessage(`{"bogus_field":1}`))
	if !errors.As(err, &e) || e.Code != CodeStrategyConfigInvalid {
		t.Fatalf("unknown field error = %v, want STRATEGY_CONFIG_INVALID", err)
	}
	// Malformed JSON fails the same fail-closed path.
	if _, err := parseTemplateConfig("REBALANCE",
		json.RawMessage(`{`)); err == nil {
		t.Fatal("malformed JSON accepted")
	}
	// An empty object parses (validation lives in validateConfig).
	if _, err := parseTemplateConfig("K", json.RawMessage(`{}`)); err != nil {
		t.Fatalf("empty config rejected at parse: %v", err)
	}
}

// ---- NextSlot schedule arithmetic ------------------------------------------

func TestNextSlot(t *testing.T) {
	from := time.Date(2026, 1, 31, 10, 30, 0, 0, time.UTC)
	if got := NextSlot(ScheduleDaily, from); !got.Equal(from.Add(24 * time.Hour)) {
		t.Fatalf("daily slot = %s", got)
	}
	if got := NextSlot(ScheduleWeekly, from); !got.Equal(from.Add(7 * 24 * time.Hour)) {
		t.Fatalf("weekly slot = %s", got)
	}
	// MONTHLY is calendar arithmetic — Jan 31 -> Feb 28 (no Feb 31),
	// never a fixed 30-day jump.
	want := from.AddDate(0, 1, 0)
	if got := NextSlot(ScheduleMonthly, from); !got.Equal(want) {
		t.Fatalf("monthly slot = %s, want %s", got, want)
	}
	// Case-insensitive; unknown schedules fall back to DAILY.
	if got := NextSlot("weekly", from); !got.Equal(from.Add(7 * 24 * time.Hour)) {
		t.Fatalf("lowercase schedule rejected: %s", got)
	}
	if got := NextSlot("HOURLY", from); !got.Equal(from.Add(24 * time.Hour)) {
		t.Fatalf("unknown schedule must default to daily: %s", got)
	}
}

// ---- drift -----------------------------------------------------------------

func rebalanceStrategy(bandPct string) *Strategy {
	band := dec(bandPct)
	return &Strategy{
		AccountID:    7,
		DriftBandPct: &band,
		Targets: map[string]decimal.Decimal{
			"USD": dec("0.5"),
			"EUR": dec("0.5"),
		},
	}
}

func TestDrift(t *testing.T) {
	ctx := context.Background()
	usd := stubUSD{rates: map[string]decimal.Decimal{
		"USD": decimal.One, "EUR": dec("1.1"),
	}}

	// Inside the band -> no run.
	s := &Service{
		balances: stubBalances{rows: []funding.BalanceRow{
			{Currency: "USD", Total: dec("50")},
			{Currency: "EUR", Total: dec("45.4545")}, // ≈ 50 USD
		}},
		usd: usd,
	}
	drift, vals, total, err := s.drift(ctx, rebalanceStrategy("5"))
	if err != nil || drift {
		t.Fatalf("in-band drift triggered: drift=%v err=%v", drift, err)
	}
	if !total.GreaterThan(dec("99")) || len(vals) != 2 {
		t.Fatalf("valuation wrong: total=%s vals=%v", total, vals)
	}

	// EUR overweight beyond the 5% band -> breach.
	s.balances = stubBalances{rows: []funding.BalanceRow{
		{Currency: "USD", Total: dec("40")},
		{Currency: "EUR", Total: dec("54.5454")}, // ≈ 60 USD -> 60% EUR
	}}
	drift, _, _, err = s.drift(ctx, rebalanceStrategy("5"))
	if err != nil || !drift {
		t.Fatalf("out-of-band drift missed: drift=%v err=%v", drift, err)
	}

	// Zero-value book never triggers (no division by empty total).
	s.balances = stubBalances{}
	drift, vals, total, err = s.drift(ctx, rebalanceStrategy("5"))
	if err != nil || drift || !total.IsZero() {
		t.Fatalf("empty book: drift=%v total=%s err=%v", drift, total, err)
	}

	// Seam errors propagate — a failed read must not silently skip.
	s.balances = stubBalances{err: errors.New("pg down")}
	if _, _, _, err = s.drift(ctx, rebalanceStrategy("5")); err == nil {
		t.Fatal("balances error swallowed")
	}
	s = &Service{
		balances: stubBalances{rows: []funding.BalanceRow{
			{Currency: "EUR", Total: dec("10")},
		}},
		usd: stubUSD{err: errors.New("oracle stale")},
	}
	if _, _, _, err = s.drift(ctx, rebalanceStrategy("5")); err == nil {
		t.Fatal("USD converter error swallowed")
	}
}

// ---- spreadGate ------------------------------------------------------------

func spreadInstrument(t *testing.T, pips string) *orders.Instrument {
	t.Helper()
	max := dec(pips)
	return &orders.Instrument{
		Symbol:        "EURUSD",
		TickSize:      dec("0.0001"), // 1 pip = 10 ticks = 0.001
		MaxSpreadPips: &max,
	}
}

func TestSpreadGate(t *testing.T) {
	ctx := context.Background()
	inst := spreadInstrument(t, "5") // ceiling ≈ 45 bps at mid 1.10

	// Unwired book fails closed — never quote on a missing snapshot.
	s := &Service{}
	if _, ok, note := s.spreadGate(ctx, inst); ok || note == "" {
		t.Fatalf("nil book passed the gate: ok=%v", ok)
	}
	s = &Service{book: stubBook{err: errors.New("pg down")}}
	if _, ok, _ := s.spreadGate(ctx, inst); ok {
		t.Fatal("snapshot error passed the gate")
	}
	s = &Service{book: stubBook{}}
	if _, ok, note := s.spreadGate(ctx, inst); ok || note == "" {
		t.Fatal("nil snapshot passed the gate")
	}
	// One-sided / empty books gate out (MARKET IOC would just expire).
	s.book = stubBook{snap: &marketapi.BookSnapshot{Symbol: "EURUSD"}}
	if _, ok, _ := s.spreadGate(ctx, inst); ok {
		t.Fatal("empty book passed the gate")
	}
	s.book = stubBook{snap: bbo("0", "0")}
	if _, ok, note := s.spreadGate(ctx, inst); ok || note == "" {
		t.Fatal("degenerate BBO passed the gate")
	}
	// 0.0060 spread at mid ≈ 54bps > ceiling ≈ 45bps -> gated.
	s.book = stubBook{snap: bbo("1.1000", "1.1060")}
	if mid, ok, note := s.spreadGate(ctx, inst); ok || note == "" {
		t.Fatalf("wide spread passed: mid=%s", mid)
	}
	// 0.0001 spread ≈ 9bps < ceiling -> open, mid is the BBO mean.
	s.book = stubBook{snap: bbo("1.1000", "1.1001")}
	mid, ok, note := s.spreadGate(ctx, inst)
	if !ok || note != "" {
		t.Fatalf("tight spread gated: ok=%v note=%q", ok, note)
	}
	if !mid.Equal(dec("1.10005")) {
		t.Fatalf("mid = %s, want 1.10005", mid)
	}
	// No ceiling configured -> any quoted book passes.
	uncapped := &orders.Instrument{Symbol: "EURUSD", TickSize: dec("0.0001")}
	s.book = stubBook{snap: bbo("1.1000", "1.2000")}
	if _, ok, _ := s.spreadGate(ctx, uncapped); !ok {
		t.Fatal("unconfigured ceiling must not gate")
	}
}

// ---- errorAs ----------------------------------------------------------------

func TestErrorAs(t *testing.T) {
	var e *excerrors.Error
	if !errorAs(errorf(CodeInternal, "wrap %d", 1), &e) || e.Code != CodeInternal {
		t.Fatalf("coded error not extracted: %v", e)
	}
	if errorAs(errors.New("plain"), &e) {
		t.Fatal("plain error matched coded extraction")
	}
	if errorAs(nil, &e) {
		t.Fatal("nil error matched coded extraction")
	}
}
