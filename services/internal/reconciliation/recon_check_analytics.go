package reconciliation

// check_analytics.go — TRADES category, ch_* legs: the ClickHouse
// analytics store diffed against the authoritative record.
//
// Three legs:
//
//	wal_vs_ch        journaled trade (older than the ingest-lag bound)
//	                 absent from the CH trades table — ETL loss
//	ch_vs_wal        CH trade row with no WAL journal record —
//	                 fabricated analytics data (never a lag artifact:
//	                 the journal write always precedes event publication)
//	ch_ohlcv         completed 1m candle buckets vs the trades-table
//	                 recompute — diffs the two independent ingest paths
//	                 (engine candle stream vs trades stream)
//
// Severity contract: every divergence is SevMismatch + WithNoHalt —
// a MISMATCH run with a P1 page, no trading suspension. Ruling: the
// system's own stance on ClickHouse absence is "reporting endpoints
// fail closed, trading continues" (gateway wires chConn nil-tolerant);
// a dirty analytics store warrants the same plane of response. The
// trades table backs MiFID II records, statements and RTS reports, so
// the loss is paged loudly — just not enforced on the trading plane.
//
// Dead letters: a journaled trade permanently absent from CH (lost
// event, ETL hole deemed unrecoverable) lands in recon_dead_letters
// under kind "trade" — acknowledged_gap instead of re-paging hourly.

import (
	"context"
	"fmt"
	"time"

	"exchange/internal/analytics"
	"exchange/pkg/decimal"
)

// defaultChLag is how long after the journal write a fill may take to
// reach CH before the leg renders a verdict — spool retries and batch
// flushes are transient states, never findings. wal_vs_ch only evaluates
// trades journaled before now−lag; the candle sampler only reads
// buckets fully closed before bound−60s.
const defaultChLag = 15 * time.Minute

// chLegs evaluates the analytics-store legs. replay == nil means the
// WAL legs could not run (coverage inconclusive upstream — journal-side
// legs degrade to INCONCLUSIVE rather than pass silently); the candle
// leg only needs CH and still executes.
func (c TradesChecker) chLegs(ctx context.Context, s Scope,
	replay *walReplay) []Finding {

	if c.Ch == nil {
		return []Finding{InconclusiveFinding(CatTrades,
			string(CatTrades), "ch_source",
			"no ClickHouse source wired — analytics store unverifiable")}
	}
	now := s.Now
	if now.IsZero() {
		now = time.Now()
	}
	lag := c.ChLag
	if lag <= 0 {
		lag = defaultChLag
	}
	bound := now.Add(-lag)

	var out []Finding
	if replay == nil {
		out = append(out, InconclusiveFinding(CatTrades,
			string(CatTrades), "wal_vs_ch",
			"WAL replay inconclusive — journal-side legs unverifiable"))
	} else {
		out = append(out, c.chTradeLegs(ctx, replay, bound)...)
	}
	out = append(out, c.chCandleLegs(ctx, bound)...)
	return out
}

// chTradeLegs diffs the CH trades table against the journal replay.
func (c TradesChecker) chTradeLegs(ctx context.Context,
	replay *walReplay, bound time.Time) []Finding {

	chRows, err := c.Ch.ChTrades(ctx)
	if err != nil {
		return []Finding{InconclusiveFinding(CatTrades,
			string(CatTrades), "ch_source",
			"clickhouse trades query failed: "+err.Error())}
	}
	chByID := make(map[int64]ChTrade, len(chRows))
	for _, t := range chRows {
		chByID[t.ID] = t
	}
	walTrades := replay.TradeMap()
	boundNs := uint64(bound.UnixNano())

	var out []Finding
	deadN := 0
	var dead map[int64]struct{}
	if c.Acks != nil {
		dead, _ = c.Acks.DeadLetters(ctx, "trade")
	}

	for id, wt := range walTrades {
		// Inside the ingest window the ETL may legitimately still be in
		// flight — only journal-committed fills past the bound are
		// verdict-able.
		if wt.TsNs >= boundNs {
			continue
		}
		if _, ok := chByID[int64(id)]; ok {
			continue
		}
		if _, ack := dead[int64(id)]; ack {
			deadN++
			continue
		}
		out = append(out, AmountFinding(CatTrades,
			tradeSubject(int64(id)), "wal_vs_ch",
			decimal.NewFromScaled(wt.QtyUnits), decimal.Zero, UnitQty).
			WithDetail(map[string]any{
				"reason": "journaled trade missing from ClickHouse analytics store",
				"instrument_id": wt.InstrumentID,
			}).WithNoHalt())
	}
	for _, t := range chRows {
		if _, ok := walTrades[uint64(t.ID)]; ok {
			continue
		}
		// A CH row whose journal evidence was already adjudicated (dead-
		// lettered) is expected state, not a phantom — same ruling as
		// wal_vs_pg's acknowledgment registry.
		if _, ack := dead[t.ID]; ack {
			deadN++
			continue
		}
		out = append(out, AmountFinding(CatTrades,
			tradeSubject(t.ID), "ch_vs_wal",
			decimal.Zero, t.Quantity, UnitQty).
			WithDetail(map[string]any{
				"reason": "analytics trade has no WAL journal record",
				"instrument_id": t.InstrumentID,
				"symbol":        t.Symbol,
			}).WithNoHalt())
	}
	if deadN > 0 {
		out = append(out, acknowledgedFinding(CatTrades,
			"ch_dead_letters", deadN))
	}
	return out
}

// chCandleLegs diffs completed 1m candle buckets between the two
// independent ingest paths — a missing or divergent bucket means one
// path lost or fabricated the aggregate.
func (c TradesChecker) chCandleLegs(ctx context.Context,
	bound time.Time) []Finding {

	pairs, err := c.Ch.ChCandleChecks(ctx, bound, 2)
	if err != nil {
		return []Finding{InconclusiveFinding(CatTrades,
			string(CatTrades), "ch_ohlcv",
			"clickhouse candle sample failed: "+err.Error())}
	}
	if len(pairs) == 0 {
		return []Finding{InconclusiveFinding(CatTrades,
			string(CatTrades), "ch_ohlcv",
			"no completed 1m buckets before the ingest bound — "+
				"candle consistency unverifiable")}
	}
	var out []Finding
	for _, p := range pairs {
		subj := fmt.Sprintf("candle:%s:%s", p.Symbol,
			p.Bucket.UTC().Format(time.RFC3339))
		switch {
		case p.Candle == nil:
			out = append(out, AmountFinding(CatTrades, subj, "ch_ohlcv",
				p.Trades.Volume, decimal.Zero, UnitQty).
				WithDetail(map[string]any{
					"reason": "trades bucket has no persisted ohlcv_1m candle",
					"symbol": p.Symbol, "bucket": p.Bucket,
				}).WithNoHalt())
		case p.Trades == nil || p.Trades.TradeCount == 0:
			// A persisted candle carrying zero volume and zero trade
			// count records nothing — matching an empty trades side is
			// agreement, not divergence (the engine candle stream emits
			// empty minute bars on tick-only activity).
			if p.Candle.TradeCount == 0 && p.Candle.Volume.IsZero() {
				continue
			}
			out = append(out, AmountFinding(CatTrades, subj, "ch_ohlcv",
				decimal.Zero, p.Candle.Volume, UnitQty).
				WithDetail(map[string]any{
					"reason": "persisted candle has no trades-table backing",
					"symbol": p.Symbol, "bucket": p.Bucket,
				}).WithNoHalt())
		default:
			var diffs []string
			if !p.Candle.Volume.Equal(p.Trades.Volume) {
				diffs = append(diffs, "volume")
			}
			if p.Candle.TradeCount != p.Trades.TradeCount {
				diffs = append(diffs, "trade_count")
			}
			if !p.Candle.High.Equal(p.Trades.High) {
				diffs = append(diffs, "high")
			}
			if !p.Candle.Low.Equal(p.Trades.Low) {
				diffs = append(diffs, "low")
			}
			if len(diffs) > 0 {
				out = append(out, AmountFinding(CatTrades, subj, "ch_ohlcv",
					p.Trades.Volume, p.Candle.Volume, UnitQty).
					WithDetail(map[string]any{
						"reason":   "candle aggregates diverge from trades recompute",
						"symbol":   p.Symbol, "bucket": p.Bucket,
						"fields":   diffs,
						"candle":   p.Candle,
						"recompute": p.Trades,
					}).WithNoHalt())
			}
		}
	}
	return out
}

// ---------------------------------------------------------------------------
// ChReconStore — production ChTradeSource over the analytics connection.
// ---------------------------------------------------------------------------

// ChReconStore serves the ch_* legs from the ClickHouse analytics
// database. Read-only — the checker never mutates the reporting store.
type ChReconStore struct {
	conn analytics.Conn
}

// NewChLegs binds the production source; conn nil → callers pass a nil
// ChTradeSource and every ch_* leg reports INCONCLUSIVE.
func NewChLegs(conn analytics.Conn) *ChReconStore {
	return &ChReconStore{conn: conn}
}

// ChTrades reads the deduped trade tape — GROUP BY trade_id collapses
// pre-merge ReplacingMergeTree versions without a FINAL scan.
func (s *ChReconStore) ChTrades(ctx context.Context) ([]ChTrade, error) {
	rows, err := s.conn.Query(ctx,
		`SELECT trade_id, any(instrument_id), any(symbol), any(qty)
		 FROM exchange_analytics.trades
		 GROUP BY trade_id`)
	if err != nil {
		return nil, err
	}
	defer func() { _ = rows.Close() }()

	var out []ChTrade
	for rows.Next() {
		var t ChTrade
		var tid uint64 // CH trade_id is UInt64 — int64 scan unsupported
		if err := rows.Scan(&tid, &t.InstrumentID, &t.Symbol,
			&t.Quantity); err != nil {
			return nil, err
		}
		t.ID = int64(tid)
		out = append(out, t)
	}
	return out, rows.Err()
}

// ChCandleChecks samples completed buckets from BOTH sides — newest
// trade-side buckets and newest persisted candles per symbol — then
// joins each against the opposite store so a bucket present on only one
// side surfaces as a nil counterpart.
func (s *ChReconStore) ChCandleChecks(ctx context.Context, bound time.Time,
	perSymbol int) ([]ChCandlePair, error) {

	if perSymbol <= 0 {
		perSymbol = 2
	}
	type key struct {
		symbol string
		bucket time.Time
	}
	seen := map[key]struct{}{}
	var keys []key
	collect := func(rows interface {
		Next() bool
		Scan(...any) error
		Close() error
		Err() error
	}) error {
		defer func() { _ = rows.Close() }()
		for rows.Next() {
			var sym string
			var b time.Time
			if err := rows.Scan(&sym, &b); err != nil {
				return err
			}
			k := key{sym, b}
			if _, dup := seen[k]; !dup {
				seen[k] = struct{}{}
				keys = append(keys, k)
			}
		}
		return rows.Err()
	}

	// Buckets strictly before bound's minute are fully closed with the
	// lag margin already applied — the newest sampled bucket ended at
	// least `lag` ago on both ingest paths.
	tradeKeys, err := s.conn.Query(ctx,
		`SELECT symbol, toStartOfMinute(ts) AS b
		 FROM exchange_analytics.trades
		 WHERE ts < ?
		 GROUP BY symbol, b
		 ORDER BY b DESC
		 LIMIT ? BY symbol`, bound, perSymbol)
	if err != nil {
		return nil, err
	}
	if err := collect(tradeKeys); err != nil {
		return nil, err
	}
	candleKeys, err := s.conn.Query(ctx,
		`SELECT symbol, bucket
		 FROM exchange_analytics.ohlcv_1m
		 WHERE bucket < toStartOfMinute(?)
		 ORDER BY bucket DESC
		 LIMIT ? BY symbol`, bound, perSymbol)
	if err != nil {
		return nil, err
	}
	if err := collect(candleKeys); err != nil {
		return nil, err
	}

	pairs := make([]ChCandlePair, 0, len(keys))
	for _, k := range keys {
		p := ChCandlePair{Symbol: k.symbol, Bucket: k.bucket}

		// Dedupe by trade_id first — ReplacingMergeTree holds unmerged
		// versions and a naive sum() inflates volume/count (proved live:
		// re-ingested 70509's three versions read as 4000/4 vs the
		// candle's deduped 2000/2).
		trows, err := s.conn.Query(ctx,
			`SELECT sum(qty), count(*), min(price), max(price) FROM (
				 SELECT trade_id,
					argMax(qty, ver)   AS qty,
					argMax(price, ver) AS price
				 FROM exchange_analytics.trades
				 WHERE symbol = ? AND toStartOfMinute(ts) = ?
				 GROUP BY trade_id)`,
			k.symbol, k.bucket)
		if err != nil {
			return nil, err
		}
		if trows.Next() {
			var b ChBucket
			var cnt uint64 // count() is UInt64 — int64 scan unsupported
			var lo, hi decimal.Decimal
			if err := trows.Scan(&b.Volume, &cnt, &lo, &hi); err != nil {
				_ = trows.Close()
				return nil, err
			}
			if cnt > 0 {
				b.TradeCount = int64(cnt)
				b.Low, b.High = lo, hi
				p.Trades = &b
			}
		}
		_ = trows.Close()

		crows, err := s.conn.Query(ctx,
			`SELECT volume, trade_count, high, low
			 FROM exchange_analytics.ohlcv_1m
			 WHERE symbol = ? AND bucket = ?`, k.symbol, k.bucket)
		if err != nil {
			return nil, err
		}
		if crows.Next() {
			var b ChBucket
			var cnt uint64 // trade_count is UInt64
			if err := crows.Scan(&b.Volume, &cnt,
				&b.High, &b.Low); err != nil {
				_ = crows.Close()
				return nil, err
			}
			b.TradeCount = int64(cnt)
			p.Candle = &b
		}
		_ = crows.Close()

		pairs = append(pairs, p)
	}
	return pairs, nil
}
