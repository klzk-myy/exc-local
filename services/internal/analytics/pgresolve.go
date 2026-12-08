package analytics

// PostgreSQL order-resolution fallback (spec §16.1 trades enrichment).
//
// OrderNew rides the `analytics` stream and TradeFill the `trades`
// stream — JetStream guarantees ordering within a stream, not across
// them — and the shared orderIndex is memory-only, so a fill can reach
// the consumer before its OrderNew has decoded (cross-stream race), be
// evicted by the FIFO bound, or predate a daemon restart. Unresolved
// buy/sell order ids used to persist as 0 in `trades` forever.
//
// The orders table is the durable source of truth: the row commits at
// admission BEFORE the engine accepts the order, so a PG "no row" answer
// means the id genuinely does not exist (synthetic/replay ids) — a
// negative answer is permanently cacheable. A bounded FIFO negative
// cache prevents a flood of unresolvable ids from becoming a per-fill
// point query against OLTP. A transient PG error is neither cached nor
// fatal: the fill row still inserts with 0s (unresolved, never guessed)
// and the error lands on analytics_pg_order_resolve_errors_total.

import (
	"context"
	"log/slog"
	"sync"
)

// OrderResolver resolves order_id -> (account, instrument) on an
// orderIndex miss. Implemented by PGOrderResolver; nil disables the
// fallback (pure tick-path deployments without OLTP).
type OrderResolver interface {
	ResolveOrder(ctx context.Context, orderID uint64) (accountID uint64, instrumentID uint32, ok bool)
}

// negCap bounds the absent-order negative cache — engine order ids are
// monotonic, so FIFO eviction approximates LRU for a bounded id space.
const negCap = 1 << 16

// PGOrderResolver is the PostgreSQL-backed OrderResolver. Point lookups
// on orders.id (PK) run sub-millisecond; the negative cache covers the
// only unbounded case (replayed/synthetic ids absent forever).
type PGOrderResolver struct {
	pg  PGQuerier
	m   *IngestMetrics
	log *slog.Logger

	mu   sync.Mutex
	neg  map[uint64]struct{}
	negQ []uint64
}

// NewPGOrderResolver wires the resolver; m may be nil (counters skipped).
func NewPGOrderResolver(pg PGQuerier, m *IngestMetrics, log *slog.Logger) *PGOrderResolver {
	if log == nil {
		log = slog.Default()
	}
	return &PGOrderResolver{pg: pg, m: m, log: log, neg: make(map[uint64]struct{})}
}

// ResolveOrder implements OrderResolver.
func (r *PGOrderResolver) ResolveOrder(ctx context.Context, orderID uint64) (uint64, uint32, bool) {
	if r.isNegative(orderID) {
		return 0, 0, false
	}
	rows, err := r.pg.Query(ctx, `
		SELECT account_id, instrument_id FROM orders WHERE id = $1`,
		int64(orderID))
	if err != nil {
		return r.fail(orderID, err)
	}
	defer rows.Close()
	if !rows.Next() {
		if err := rows.Err(); err != nil {
			return r.fail(orderID, err)
		}
		r.negative(orderID)
		r.miss()
		return 0, 0, false
	}
	var acct, inst int64
	if err := rows.Scan(&acct, &inst); err != nil {
		return r.fail(orderID, err)
	}
	r.hit()
	return uint64(acct), uint32(inst), true
}

func (r *PGOrderResolver) fail(orderID uint64, err error) (uint64, uint32, bool) {
	r.err()
	r.log.Warn("order resolve failed — fill rows stay unresolved",
		"order_id", orderID, "err", err)
	return 0, 0, false
}

func (r *PGOrderResolver) isNegative(orderID uint64) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	_, ok := r.neg[orderID]
	return ok
}

func (r *PGOrderResolver) negative(orderID uint64) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if len(r.neg) >= negCap {
		delete(r.neg, r.negQ[0])
		r.negQ = r.negQ[1:]
	}
	if _, ok := r.neg[orderID]; !ok {
		r.neg[orderID] = struct{}{}
		r.negQ = append(r.negQ, orderID)
	}
}

func (r *PGOrderResolver) hit() {
	if r.m != nil {
		r.m.incPGResolveHits()
	}
}

func (r *PGOrderResolver) miss() {
	if r.m != nil {
		r.m.incPGResolveMisses()
	}
}

func (r *PGOrderResolver) err() {
	if r.m != nil {
		r.m.incPGResolveErrs()
	}
}
