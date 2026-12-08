// Wire-path of the order pipeline: FlatBuffers encoding onto the
// exc.wire schema (core/proto/exchange.fbs), the per-shard submitter over
// the shared-memory/Aeron channel (internal/ipc), the outbound consumer
// that keeps the read model honest, and the pending-confirmation
// registry that makes "cancel returns after core confirmation" real.
package orders

import (
	"context"
	"sync"
	"sync/atomic"
	"time"

	flatbuffers "github.com/google/flatbuffers/go"

	"exchange/internal/ipc"
	"exchange/internal/ipc/wire"
	"exchange/internal/tracing"
	"exchange/pkg/decimal"
)

// ---------------------------------------------------------------------------
// Encoding — exc.wire Event envelopes
// ---------------------------------------------------------------------------

// Cancel-reason codes mirror the C++ kWalCancelReason* constants
// (core/include/matching/WalWriter.hpp) — the engine stamps them on the
// outbound OrderCancel so the read model can tell an OCO sibling cancel
// (7) from a user cancel (0).
const (
	CancelReasonUser         = 0
	CancelReasonExpired      = 1
	CancelReasonStp          = 2
	CancelReasonFokUnfilled  = 3
	CancelReasonIocRemainder = 4
	CancelReasonSlippage     = 5
	CancelReasonExecRange    = 6
	// CancelReasonOcoLink — sibling leg reached terminal FILLED first;
	// this leg was cancelled atomically in the same engine dispatch
	// (spec §6.5). The doomed-leg inbound reject shares the reason.
	CancelReasonOcoLink = 7
)

// EncodeCancelEvent serializes Event{seq, ts, OrderCancel{order_id, account_id}}.
func EncodeCancelEvent(b *flatbuffers.Builder, seq, ts uint64, orderID, accountID uint64) []byte {
	wire.OrderCancelStart(b)
	wire.OrderCancelAddOrderId(b, orderID)
	wire.OrderCancelAddAccountId(b, accountID)
	oc := wire.OrderCancelEnd(b)

	wire.EventStart(b)
	wire.EventAddSeq(b, seq)
	wire.EventAddTs(b, ts)
	wire.EventAddTypeType(b, wire.EventTypeOrderCancel)
	wire.EventAddType(b, oc)
	b.Finish(wire.EventEnd(b))
	return b.FinishedBytes()
}

// EncodeAmendEvent serializes Event{seq, ts, OrderAmend{...}}. The wire
// convention is 0=unchanged for price/qty/stop/display_qty/gtd_expiry_ns
// and trigger_source 0xFF=unchanged; order_seq is the engine's §6.9 #1
// amend fence (stale → STALE_MODIFY in-core).
func EncodeAmendEvent(b *flatbuffers.Builder, seq, ts uint64,
	orderID, orderSeq uint64, price, qty, stop, gtdExpiryNs, displayQty int64,
	triggerSource byte) []byte {
	wire.OrderAmendStart(b)
	wire.OrderAmendAddOrderId(b, orderID)
	wire.OrderAmendAddOrderSeq(b, orderSeq)
	wire.OrderAmendAddPrice(b, price)
	wire.OrderAmendAddQty(b, qty)
	wire.OrderAmendAddStopPrice(b, stop)
	wire.OrderAmendAddGtdExpiryNs(b, gtdExpiryNs)
	wire.OrderAmendAddDisplayQty(b, displayQty)
	wire.OrderAmendAddTriggerSource(b, triggerSource)
	oa := wire.OrderAmendEnd(b)

	wire.EventStart(b)
	wire.EventAddSeq(b, seq)
	wire.EventAddTs(b, ts)
	wire.EventAddTypeType(b, wire.EventTypeOrderAmend)
	wire.EventAddType(b, oa)
	b.Finish(wire.EventEnd(b))
	return b.FinishedBytes()
}

// EncodeOcoLinkEvent serializes Event{seq, ts, OcoLink{link_id, order_id_a,
// order_id_b, account_id, instrument_id}} — the Phase-14 Task 14.3.1
// pair-linkage command (spec §6.2/§6.5). It MUST be sent on the shard
// ring BEFORE either leg's OrderNew: the SPSC ring preserves order, so the
// engine installs the link while both legs are still unplaced.
func EncodeOcoLinkEvent(b *flatbuffers.Builder, seq, ts, linkID,
	orderIDA, orderIDB, accountID uint64, instrumentID uint32) []byte {
	wire.OcoLinkStart(b)
	wire.OcoLinkAddLinkId(b, linkID)
	wire.OcoLinkAddOrderIdA(b, orderIDA)
	wire.OcoLinkAddOrderIdB(b, orderIDB)
	wire.OcoLinkAddAccountId(b, accountID)
	wire.OcoLinkAddInstrumentId(b, instrumentID)
	ol := wire.OcoLinkEnd(b)

	wire.EventStart(b)
	wire.EventAddSeq(b, seq)
	wire.EventAddTs(b, ts)
	wire.EventAddTypeType(b, wire.EventTypeOcoLink)
	wire.EventAddType(b, ol)
	b.Finish(wire.EventEnd(b))
	return b.FinishedBytes()
}

// BasketLegWire is the SubmitBasket leg rendered to wire units — side as
// the wire.Side ordinal, qty/limit_price in 1e8 ticks, order_id the
// persisted leg orders row, shard_id the instrument's home shard.
type BasketLegWire struct {
	ShardID      uint32
	InstrumentID uint32
	OrderID      uint64
	Side         wire.Side
	QtyUnits     int64
	LimitPrice   int64
}

// EncodeBasketSubmitEvent serializes
// Event{seq, ts, BasketSubmit{op_hi, op_lo, account_id, legs[]}} — the
// Phase-3 Task 4 cross-shard basket ingress frame (spec §2.2a). The
// coordinator's op dedup makes re-sends idempotent.
func EncodeBasketSubmitEvent(b *flatbuffers.Builder, seq, ts, opHi, opLo,
	accountID uint64, legs []BasketLegWire) []byte {
	// BasketLeg is a table — build every leg offset first (tables cannot
	// nest inside StartVector), then the vector of offsets back-to-front.
	offs := make([]flatbuffers.UOffsetT, len(legs))
	for i := range legs {
		wire.BasketLegStart(b)
		wire.BasketLegAddShardId(b, legs[i].ShardID)
		wire.BasketLegAddInstrumentId(b, legs[i].InstrumentID)
		wire.BasketLegAddOrderId(b, legs[i].OrderID)
		wire.BasketLegAddSide(b, legs[i].Side)
		wire.BasketLegAddQty(b, legs[i].QtyUnits)
		wire.BasketLegAddLimitPrice(b, legs[i].LimitPrice)
		offs[i] = wire.BasketLegEnd(b)
	}
	wire.BasketSubmitStartLegsVector(b, len(legs))
	for i := len(offs) - 1; i >= 0; i-- {
		b.PrependUOffsetT(offs[i])
	}
	lv := b.EndVector(len(legs))

	wire.BasketSubmitStart(b)
	wire.BasketSubmitAddOpIdHi(b, opHi)
	wire.BasketSubmitAddOpIdLo(b, opLo)
	wire.BasketSubmitAddAccountId(b, accountID)
	wire.BasketSubmitAddLegs(b, lv)
	bs := wire.BasketSubmitEnd(b)

	wire.EventStart(b)
	wire.EventAddSeq(b, seq)
	wire.EventAddTs(b, ts)
	wire.EventAddTypeType(b, wire.EventTypeBasketSubmit)
	wire.EventAddType(b, bs)
	b.Finish(wire.EventEnd(b))
	return b.FinishedBytes()
}

// stpModeByte maps the §5.4 stp_mode string onto the engine's StpMode
// ordinal (core Order.hpp: 0..4); "" → 0xFF unset so the engine resolves
// order → account default → CANCEL_NEWEST (Task 2.3.21).
func stpModeByte(mode string) byte {
	switch mode {
	case "CANCEL_NEWEST":
		return 0
	case "CANCEL_OLDEST":
		return 1
	case "CANCEL_BOTH":
		return 2
	case "DECREMENT":
		return 3
	case "NONE":
		return 4
	default:
		return 0xFF
	}
}

// pegModeByte maps the §5.4 peg_mode vocabulary onto the Phase-16 wire
// ordinals (exchange.fbs OrderNew.peg_mode).
func pegModeByte(mode string) byte {
	switch mode {
	case PegModeMid:
		return 1
	case PegModePrimary:
		return 2
	case PegModeMarket:
		return 3
	default:
		return 0
	}
}

// triggerSourceByte maps migration-066 trigger_source onto the wire
// ordinals; the empty string means LAST_PRICE (column default).
func triggerSourceByte(src string) byte {
	switch src {
	case TriggerSourceMark:
		return 1
	case TriggerSourceIndex:
		return 2
	default:
		return 0 // "" / LAST_PRICE
	}
}

// triggerSourceAmendByte is the OrderAmend variant: 0xFF = unchanged on
// the amend wire, so an absent field is never mistaken for a LAST_PRICE
// switch request.
func triggerSourceAmendByte(src string) byte {
	if src == "" {
		return 0xFF
	}
	return triggerSourceByte(src)
}

// trailUnitByte maps the §5.4 trailing-unit vocabulary onto the engine's
// kTrailUnit* wire ordinals (core/include/book/Order.hpp).
func trailUnitByte(unit string) byte {
	switch unit {
	case TrailUnitPips:
		return 1
	case TrailUnitPercentage:
		return 2
	case TrailUnitAbsolute:
		return 3
	default:
		return 0
	}
}

// trailingOffsetWire renders the request's trailing distance into the
// wire's unit-denominated int64: PIPS → whole pips, PERCENTAGE → pct×100,
// ABSOLUTE → 1e8-scaled ticks. Validation guarantees integrality of the
// PIPS/PERCENTAGE forms.
func trailingOffsetWire(off *decimal.Decimal, unit string) int64 {
	if off == nil {
		return 0
	}
	switch unit {
	case TrailUnitPips:
		return off.IntPart()
	case TrailUnitPercentage:
		return off.Shift(2).IntPart()
	default: // ABSOLUTE — a quote-currency distance in ticks
		return decimal.Scaled(*off)
	}
}

// orderNewMsg maps a validated submit onto wire.OrderNewMsg. req carries
// the request-only fields the orders row doesn't materialize (gtd_expiry);
// the persisted Order supplies the rest.
func orderNewMsg(o *Order, acct *Account, req *SubmitRequest) ipc.OrderNewMsg {
	m := ipc.OrderNewMsg{
		OrderID:       uint64(o.ID),
		AccountID:     uint64(o.AccountID),
		InstrumentID:  uint32(o.InstrumentID),
		ClientOrderID: o.ClientOrderID,
		StpMode:       0xFF,
	}
	if o.Side == SideSell {
		m.Side = wire.SideSell
	} else {
		m.Side = wire.SideBuy
	}
	switch o.OrderType {
	case TypeMarket, TypeMOO, TypeMOC:
		// MOO/MOC reach the wire only through the auction injector —
		// they uncross as plain MARKET orders in the armed CALL book.
		m.Type = wire.OrderTypeMarket
	case TypeLimit:
		m.Type = wire.OrderTypeLimit
	case TypeStop:
		m.Type = wire.OrderTypeStopMarket
	case TypeStopLimit:
		m.Type = wire.OrderTypeStopLimit
	case TypeIceberg:
		m.Type = wire.OrderTypeIceberg
	case TypePeg:
		m.Type = wire.OrderTypePeg
	}
	switch o.TimeInForce {
	case TIFIOC:
		m.TIF = wire.TimeInForceIOC
	case TIFFOK:
		m.TIF = wire.TimeInForceFOK
	case TIFGTD:
		m.TIF = wire.TimeInForceGTD
	case TIFDAY:
		m.TIF = wire.TimeInForceDAY
	default:
		m.TIF = wire.TimeInForceGTC
	}
	m.Qty = decimal.Scaled(o.Quantity)
	if o.Price != nil {
		m.Price = decimal.Scaled(*o.Price)
	}
	if o.StopPrice != nil {
		m.StopPrice = decimal.Scaled(*o.StopPrice)
	}
	if o.DisplayQty != nil {
		m.DisplayQty = decimal.Scaled(*o.DisplayQty)
	}
	m.StpMode = stpModeByte(o.STPMode)
	if o.PostOnly {
		m.Flags |= 1
	}
	if o.ReduceOnly {
		m.Flags |= 2
	}
	// Phase-16 Task 16.3.13/16.3.16 flags ride bits 2/3 (schema comment).
	if o.Hidden {
		m.Flags |= 4
	}
	if o.GSLO {
		m.Flags |= 8
	}
	// Phase-16 Task 16.3.10/.11/.17 aux — the engine sibling decodes;
	// zeros are the wire "unset" convention.
	if o.PegMode != nil {
		m.PegMode = pegModeByte(*o.PegMode)
	}
	if o.PegOffset != nil {
		m.PegOffset = decimal.Scaled(*o.PegOffset)
	}
	if o.PegLimit != nil {
		m.PegLimit = decimal.Scaled(*o.PegLimit)
	}
	m.TriggerSource = triggerSourceByte(o.TriggerSource)
	if acct != nil && acct.TradeGroupID != nil {
		m.TradeGroupID = uint32(*acct.TradeGroupID)
	}
	if req != nil {
		if req.GTDExpiry != nil {
			m.GtdExpiryNs = req.GTDExpiry.UnixNano()
		}
		// Phase-3 Task 2 wire-up: the trailing triplet + activation price
		// turn a StopMarket wire order into the engine's TRAILING_STOP;
		// discretionary_offset_pips arms the §6.11 hidden band.
		m.TrailingOffsetUnit = trailUnitByte(req.TrailingOffsetUnit)
		m.TrailingOffset = trailingOffsetWire(req.TrailingOffset, req.TrailingOffsetUnit)
		if req.ActivationPrice != nil {
			m.ActivationPrice = decimal.Scaled(*req.ActivationPrice)
		}
		if req.DiscretionaryOffsetPips != nil {
			m.DiscretionaryOffsetPips = req.DiscretionaryOffsetPips.IntPart()
		}
	}
	return m
}

// ---------------------------------------------------------------------------
// Submitter — per-shard outbound channel fan-out
// ---------------------------------------------------------------------------

// Submitter abstracts the engine-bound transport so tests can fake it.
type Submitter interface {
	// Send publishes one encoded event to the shard's in-ring. Returns
	// ENGINE_OVERLOAD on a full ring (§2.7.3 backpressure) and
	// SERVICE_DEGRADED when the engine image is absent/unmappable.
	Send(ctx context.Context, shard uint16, payload []byte) error
	// Channel exposes the underlying channel for the event consumer.
	Channel(shard uint16) (*ipc.Channel, error)
}

// ShmSubmitter opens {base}_{shard}_in rings lazily as the gateway
// producer. The C++ core creates the images; a missing image fails
// closed with SERVICE_DEGRADED.
type ShmSubmitter struct {
	base string
	mu   sync.Mutex
	ch   map[uint16]*ipc.Channel
	// wmu serializes TryWrite across all producer goroutines: every REST
	// handler calls Send concurrently, but the shm ring is SPSC — a
	// check-then-act head (load h, store h+1) loses updates under
	// parallel writers, and a stale h+1 store rewinds head behind the
	// consumer's committed tail. The consumer then consumes slots the
	// producer never committed (tail overshoots head) and the ring
	// wedges permanently — observed as phantom tail growth + all writes
	// refused (ENGINE_OVERLOAD). One mutex for all shards: TryWrite is
	// ~100ns and never spins, so cross-shard serialization is free.
	wmu sync.Mutex
}

func NewShmSubmitter(base string) *ShmSubmitter {
	if base == "" {
		base = ipc.DefaultShmBase
	}
	return &ShmSubmitter{base: base, ch: make(map[uint16]*ipc.Channel)}
}

func (s *ShmSubmitter) Channel(shard uint16) (*ipc.Channel, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if c, ok := s.ch[shard]; ok {
		return c, nil
	}
	c, err := ipc.OpenChannel(s.base, shard, ipc.EndpointGateway, false,
		ipc.DefaultRingCapacity, ipc.DefaultRingSlotPayload)
	if err != nil {
		return nil, codeErr("SERVICE_DEGRADED",
			"engine IPC channel shard %d unavailable: %v", shard, err)
	}
	s.ch[shard] = c
	return c, nil
}

func (s *ShmSubmitter) Send(ctx context.Context, shard uint16, payload []byte) error {
	c, err := s.Channel(shard)
	if err != nil {
		return err
	}
	// Task 9.3.11 — HTTP -> Aeron -> C++ trace continuity: prepend the
	// 64B EXCTRACE block when the caller carries a span context. The
	// engine decodes the Event at +64 when the magic is present and
	// echoes the block verbatim on emitted frames. Untraced sends keep
	// the legacy layout. Tracing never rejects traffic: a frame that
	// would exceed the slot with the block ships untraced, never
	// dropped.
	if _, ok := tracing.SpanContextFrom(ctx); ok &&
		len(payload)+tracing.AeronTraceHeaderLen <= int(ipc.DefaultRingSlotPayload) {
		frame := make([]byte, tracing.AeronTraceHeaderLen+len(payload))
		tracing.InjectAeronTrace(ctx, frame[:tracing.AeronTraceHeaderLen])
		copy(frame[tracing.AeronTraceHeaderLen:], payload)
		payload = frame
	}
	// SPSC discipline: the ring has exactly one logical writer, so the
	// slot-claim + head-advance must be atomic w.r.t. other handlers.
	s.wmu.Lock()
	ok := c.Send(payload)
	s.wmu.Unlock()
	if !ok {
		return codeErr("ENGINE_OVERLOAD",
			"ingress ring for shard %d is full", shard)
	}
	return nil
}

// ---------------------------------------------------------------------------
// Per-shard sequence allocator + pending-confirmation registry
// ---------------------------------------------------------------------------

// seqAllocator mints strictly-increasing per-shard event sequences.
// Seeded with the wall clock so restarts never reuse a lower seq than a
// live engine has already fenced (§6.9 #1 amend fence).
type seqAllocator struct{ v atomic.Uint64 }

func newSeqAllocator() *seqAllocator {
	a := &seqAllocator{}
	a.v.Store(uint64(time.Now().UnixNano()))
	return a
}

func (a *seqAllocator) Next() uint64 { return a.v.Add(1) }

// pendingCancel tracks an in-flight cancel awaiting the engine's
// outbound OrderCancel echo.
type pendingCancel struct {
	orderID   uint64
	done      chan struct{}
	succeeded atomic.Bool
}

// pendingSubmit tracks an in-flight order submit awaiting the engine's
// admission verdict (submit-ack gate, spec §27). The out-ring resolves it
// on the FIRST of: OrderAck (accepted — WAL-committed past every gate),
// OrderCancel echo (rejected — unsolicited terminal notice), or a
// TradeFill leg naming it (accepted and already matching). done closes
// once; accepted records the verdict; walSeq carries the ORDER_NEW
// journal seq the engine proved on ack.
type pendingSubmit struct {
	orderID  uint64
	done     chan struct{}
	accepted atomic.Bool
	walSeq   atomic.Uint64
}

// pendingConfirms is the correlation registry between dispatched
// cancels/submits and the out-ring consumer. Registration MUST precede
// Send — the echo may land faster than the register call otherwise.
type pendingConfirms struct {
	mu      sync.Mutex
	m       map[uint64]*pendingCancel
	submits map[uint64]*pendingSubmit
}

func newPendingConfirms() *pendingConfirms {
	return &pendingConfirms{m: make(map[uint64]*pendingCancel),
		submits: make(map[uint64]*pendingSubmit)}
}

// register installs the wait channel; caller must deregister on return.
func (p *pendingConfirms) register(orderID uint64) *pendingCancel {
	pc := &pendingCancel{orderID: orderID, done: make(chan struct{})}
	p.mu.Lock()
	p.m[orderID] = pc
	p.mu.Unlock()
	return pc
}

func (p *pendingConfirms) deregister(orderID uint64) {
	p.mu.Lock()
	delete(p.m, orderID)
	p.mu.Unlock()
}

// resolve is called by the consumer when an outbound OrderCancel names
// an order we are waiting on. First resolution wins — the entry is
// removed under the mutex, so exactly one echo can ever close done; a
// second echo for the same order (engine expiry racing a user cancel)
// finds nothing and is a terminal read-model event only. The waiter's
// deferred deregister is then a harmless delete of an absent key.
func (p *pendingConfirms) resolve(orderID uint64) bool {
	p.mu.Lock()
	pc, ok := p.m[orderID]
	if ok {
		delete(p.m, orderID)
	}
	p.mu.Unlock()
	if !ok {
		return false
	}
	pc.succeeded.Store(true)
	close(pc.done)
	return true
}

// registerSubmit installs the submit wait channel; caller must
// deregisterSubmit on return.
func (p *pendingConfirms) registerSubmit(orderID uint64) *pendingSubmit {
	ps := &pendingSubmit{orderID: orderID, done: make(chan struct{})}
	p.mu.Lock()
	p.submits[orderID] = ps
	p.mu.Unlock()
	return ps
}

func (p *pendingConfirms) deregisterSubmit(orderID uint64) {
	p.mu.Lock()
	delete(p.submits, orderID)
	p.mu.Unlock()
}

// resolveSubmit is called by the consumer on the first engine verdict
// for a pending submit: OrderAck/TradeFill pass accepted=true (the ack's
// walSeq is carried for diagnostics), an OrderCancel echo passes false
// (admission reject). First resolution wins — the entry is removed under
// the mutex, so exactly one verdict can ever close done. Removal IS the
// win: a marketable order emits one TradeFill per swept level plus the
// remainder cancel echo inside a single drain batch, long before the
// waiter's deferred deregister runs — without first-win removal the
// second verdict double-closed the channel (panic swallowed by the
// consumer decode guard as a fake malformed frame) and clobbered
// accepted true->false, surfacing a filled order as ORDER_REJECTED. Late
// events find no entry and stay terminal read-model events only.
func (p *pendingConfirms) resolveSubmit(orderID uint64, accepted bool,
	walSeq uint64) bool {
	p.mu.Lock()
	ps, ok := p.submits[orderID]
	if ok {
		delete(p.submits, orderID)
	}
	p.mu.Unlock()
	if !ok {
		return false
	}
	ps.accepted.Store(accepted)
	ps.walSeq.Store(walSeq)
	close(ps.done)
	return true
}

// ---------------------------------------------------------------------------
// Outbound consumer — keeps the orders read model honest
// ---------------------------------------------------------------------------

// Consumer drains each shard's out-ring: TradeFill events fold into
// filled_qty/avg_fill_price; OrderCancel events mark orders CANCELLED and
// resolve pending cancel confirmations (the engine emits the same event
// for user cancels and reject-driven removals — spec wire contract).
type Consumer struct {
	sub     Submitter
	store   Store
	pending *pendingConfirms
	bufSize int
	// onFill is the optional Phase-12 Task 12.3.5 order_filled
	// notification seam — invoked once per order id after each
	// TradeFill is applied to the read model. It runs inline on the
	// consumer goroutine; implementations must be cheap, non-blocking
	// and panic-safe (the hook swallows its own errors).
	onFill func(orderID int64, price, qty decimal.Decimal)
	// onGSLOFill is the Phase-16 Task 16.3.16 gap-absorption seam —
	// invoked per order id on every TradeFill; *algo.GSLOService.OnFill
	// detects gslo orders filled worse than their guaranteed stop and
	// posts the insurance-fund compensation journal. Same inline/
	// panic-safe contract as onFill.
	onGSLOFill func(orderID int64, price, qty decimal.Decimal)
	// onCancel is the Phase-16 composite-lifecycle seam — invoked once
	// per outbound OrderCancel echo after ApplyCancel lands. The
	// bracket/order-list/auction state machines fan out from it
	// (Service.OnCancel). Same inline/panic-safe contract as onFill.
	onCancel func(orderID int64, reason uint8)
	// frameTap is the settlement feed seam (Phase-03 Task 3.3.10): this
	// consumer is the out-ring's sole reader (SPSC contract), so the
	// settlement FillConsumer observes frames here rather than attaching
	// a second ring reader. Invoked per drained frame with its source
	// shard, before handle() decodes it, inline on the consumer
	// goroutine — implementations must copy the payload if they retain
	// it (the drain buffer is reused), must be panic-safe, and must not
	// block indefinitely (a stalled tap stalls the read-model drain).
	frameTap func(shard uint16, payload []byte)
	// pollInterval bounds the drain loop cadence; ~50µs production-tight,
	// larger in tests is fine.
	pollInterval time.Duration
	// batchBuf accumulates decoded read-model ops across a drain pass so
	// the store applies them as one pipelined batch instead of one PG
	// round-trip per frame — the single consumer goroutine is the drain
	// bottleneck otherwise. batchCap bounds the buffer.
	batchBuf []readModelOp
	batchCap int
	// hookQs carry fill/cancel observer firings to dedicated workers
	// so per-event notification resolution (order→account→user → Notify)
	// never runs inline on the drain loop. Sharded by orderID so every
	// op for one order lands on the same worker — per-order fill→cancel
	// ordering is preserved while unrelated orders parallelize. Created
	// in Run when any hook is bound; nil → hooks fire synchronously
	// (tests, FIX path).
	hookQs []chan hookOp
	// malformed counts frames dropped by the decode panic-guard in
	// handle (Phase-13.5 pen-test remediation): a corrupt shm slot must
	// poison one frame, never the consumer goroutine.
	malformed atomic.Int64
	// tracer is the optional Task-9.3.11 continuation seam — when bound,
	// each frame that arrives carrying the C++-echoed EXCTRACE block
	// mints one CONSUMER span remote-parented on it. Nil → the block is
	// still stripped before decode; spans simply aren't emitted.
	tracer *tracing.Tracer
}

func NewConsumer(sub Submitter, store Store, pending *pendingConfirms) *Consumer {
	return &Consumer{
		sub: sub, store: store, pending: pending,
		bufSize: 64 << 10, pollInterval: 20 * time.Microsecond,
		batchCap: 512,
	}
}

// readModelOpKind selects the deferred orders read-model mutation.
type readModelOpKind uint8

const (
	readModelOpFill readModelOpKind = iota
	readModelOpCancel
	readModelOpCancelReason
	readModelOpAck
)

// readModelOp is one decoded out-ring mutation: a fill fold
// (filled_qty/avg_fill_price/status) or a cancel/expiry status flip.
// audits piggybacks OCO-sibling audit entries written at flush.
type readModelOp struct {
	kind    readModelOpKind
	orderID int64
	price   decimal.Decimal
	qty     decimal.Decimal
	reason  uint8
	audits  []AuditEntry
}

// hookOp defers one observer firing (notification/GSLO/cancel seams) to
// the hook worker — it always lands after the op's read-model apply.
type hookOp struct {
	fill    bool
	orderID int64
	price   decimal.Decimal
	qty     decimal.Decimal
	reason  uint8
}

// WithFillHook wires the optional per-fill observer (notification
// pipeline). Nil hook → zero overhead.
func (c *Consumer) WithFillHook(h func(orderID int64, price, qty decimal.Decimal)) *Consumer {
	c.onFill = h
	return c
}

// WithGSLOHook wires the Phase-16 Task 16.3.16 guaranteed-stop fill
// observer (insurance-fund gap absorption). Nil hook → zero overhead.
func (c *Consumer) WithGSLOHook(h func(orderID int64, price, qty decimal.Decimal)) *Consumer {
	c.onGSLOFill = h
	return c
}

// WithCancelHook wires the Phase-16 composite/auction cancel observer —
// fired once per engine OrderCancel echo (reason = the wire cancel
// code: 0 user, 1 expired, 7 OCO sibling, …). Nil hook → zero overhead.
func (c *Consumer) WithCancelHook(h func(orderID int64, reason uint8)) *Consumer {
	c.onCancel = h
	return c
}

// WithFrameTap binds the raw-frame settlement tap (Phase-03 Task 3.3.10).
// The tap observes every drained out-ring frame with its source shard —
// this consumer remains the ring's single reader.
func (c *Consumer) WithFrameTap(t func(shard uint16, payload []byte)) *Consumer {
	c.frameTap = t
	return c
}

// WithTracer binds the span exporter used for the engine->Go trace hop
// (Task 9.3.11). Nil keeps the no-span path.
func (c *Consumer) WithTracer(t *tracing.Tracer) *Consumer {
	c.tracer = t
	return c
}

// fireFill invokes the hooks under a panic guard — a misbehaving emitter
// must never kill the read-model consumer.
func (c *Consumer) fireFill(orderID int64, price, qty decimal.Decimal) {
	if c.onFill == nil && c.onGSLOFill == nil {
		return
	}
	defer func() { _ = recover() }()
	if c.onFill != nil {
		c.onFill(orderID, price, qty)
	}
	if c.onGSLOFill != nil {
		c.onGSLOFill(orderID, price, qty)
	}
}

// fireCancel invokes the cancel hook under the same panic guard —
// a misbehaving observer must never kill the read-model consumer.
func (c *Consumer) fireCancel(orderID int64, reason uint8) {
	if c.onCancel == nil {
		return
	}
	defer func() { _ = recover() }()
	c.onCancel(orderID, reason)
}

// fireFrameTap invokes the settlement frame tap panic-guarded — a tap
// panic must never kill the sole out-ring reader.
func (c *Consumer) fireFrameTap(shard uint16, payload []byte) {
	defer func() { _ = recover() }()
	c.frameTap(shard, payload)
}

// Run polls the given shards' out-rings until ctx is cancelled. The
// drain loop decodes frames into readModelOps and flushes them to the
// store as one pipelined batch per pass (pgx.SendBatch) — observer
// hooks (notification/GSLO/cancel seams) fire on a dedicated worker so
// their PG/account lookups never stall the ring drain.
func (c *Consumer) Run(ctx context.Context, shards []uint16) {
	type bound struct {
		shard uint16
		ch    *ipc.Channel
	}
	var chans []bound
	for _, sh := range shards {
		ch, err := c.sub.Channel(sh)
		if err != nil {
			continue // engine offline — fail closed is the submitter's job
		}
		chans = append(chans, bound{sh, ch})
	}
	if c.hookQs == nil &&
		(c.onFill != nil || c.onGSLOFill != nil || c.onCancel != nil) {
		// Bounded queues: a wedged hook pipeline backpressures the drain
		// rather than dropping observer work — same contract as the
		// settlement frame tap. 16 workers shard the ~10 sequential
		// PG/Redis RTTs each fill leg fans out to; orderID-keyed routing
		// keeps one order's hooks strictly sequential.
		const workers = 16
		c.hookQs = make([]chan hookOp, workers)
		for w := 0; w < workers; w++ {
			q := make(chan hookOp, 1<<12)
			c.hookQs[w] = q
			go func() {
				for {
					select {
					case h := <-q:
						if h.fill {
							c.fireFill(h.orderID, h.price, h.qty)
						} else {
							c.fireCancel(h.orderID, h.reason)
						}
					case <-ctx.Done():
						return
					}
				}
			}()
		}
	}
	bg := context.Background()
	buf := make([]byte, c.bufSize)
	// Flush pipeline: the drain loop hands full op batches to a single
	// worker so the SendBatch+audit PG waits of batch N overlap the
	// poll/decode of batch N+1 — previously every flush stalled the
	// sole ring reader for ~2 round trips and let occupancy spike into
	// the shed threshold. One worker keeps cross-batch apply ordering
	// (fill→cancel on the same row stays sequential); the bounded
	// queue preserves fail-closed backpressure on the drain.
	flushQ := make(chan []readModelOp, 8)
	flushPool := &sync.Pool{New: func() any {
		return make([]readModelOp, 0, c.batchCap)
	}}
	flushDone := make(chan struct{})
	go func() {
		defer close(flushDone)
		for ops := range flushQ {
			c.applyOps(bg, ops)
			flushPool.Put(ops[:0])
		}
	}()
	defer func() {
		close(flushQ)
		<-flushDone
	}()
	flush := func(ops []readModelOp) {
		select {
		case flushQ <- ops:
		case <-ctx.Done():
			c.applyOps(bg, ops) // shutdown: apply inline, never drop
		}
	}
	for {
		select {
		case <-ctx.Done():
			if len(c.batchBuf) > 0 {
				flush(c.batchBuf)
				c.batchBuf = c.batchBuf[:0]
			}
			return
		default:
		}
		idle := true
		for _, b := range chans {
			for {
				n := b.ch.Poll(buf)
				if n <= 0 {
					break
				}
				idle = false
				if c.frameTap != nil {
					c.fireFrameTap(b.shard, buf[:n])
				}
				c.collect(buf[:n], &c.batchBuf)
				if len(c.batchBuf) >= c.batchCap {
					flush(c.batchBuf)
					c.batchBuf = flushPool.Get().([]readModelOp)[:0]
				}
			}
		}
		if len(c.batchBuf) > 0 {
			flush(c.batchBuf)
			c.batchBuf = flushPool.Get().([]readModelOp)[:0]
		}
		if idle {
			select {
			case <-ctx.Done():
				return
			case <-time.After(c.pollInterval):
			}
		}
	}
}

// applyOps applies one op batch — read-model updates and their audit
// rows go out in a single SendBatch round-trip when the store supports
// it (PgStore); otherwise it degrades to the per-op calls. Hook
// firings are handed to the hook worker afterwards (or fired inline
// when no worker exists — preserving ordering apply → observe).
func (c *Consumer) applyOps(ctx context.Context, ops []readModelOp) {
	if len(ops) == 0 {
		return
	}
	var audits []AuditEntry
	for _, op := range ops {
		audits = append(audits, op.audits...)
	}
	if b, ok := c.store.(interface {
		applyReadModelOps(context.Context, []readModelOp, []AuditEntry) error
	}); ok {
		_ = b.applyReadModelOps(ctx, ops, audits)
	} else {
		for _, op := range ops {
			c.applyOp(ctx, op)
		}
		if len(audits) > 0 {
			_ = c.store.WriteAudit(ctx, audits)
		}
	}
	for _, op := range ops {
		c.pushHook(hookOp{
			fill:    op.kind == readModelOpFill,
			orderID: op.orderID,
			price:   op.price,
			qty:     op.qty,
			reason:  op.reason,
		})
	}
}

// applyOp runs one read-model op through the unbatched store methods —
// the fallback for stores without the pipelined apply (tests, FIX).
func (c *Consumer) applyOp(ctx context.Context, op readModelOp) {
	switch op.kind {
	case readModelOpFill:
		_ = c.store.ApplyFill(ctx, op.orderID, op.price, op.qty)
	case readModelOpAck:
		// Engine admission proof — PENDING→ACTIVE only (MarkActive is
		// status-guarded, so a terminal row is left alone and a divergent
		// late ack surfaces through reconciliation, never silently).
		_ = c.store.MarkActive(ctx, op.orderID)
	case readModelOpCancelReason:
		if rs, ok := c.store.(interface {
			ApplyCancelReason(context.Context, int64, uint8) error
		}); ok {
			_ = rs.ApplyCancelReason(ctx, op.orderID, op.reason)
		} else {
			_ = c.store.ApplyCancel(ctx, op.orderID)
		}
	default:
		_ = c.store.ApplyCancel(ctx, op.orderID)
	}
	if len(op.audits) > 0 {
		_ = c.store.WriteAudit(ctx, op.audits)
	}
}

// pushHook hands a firing to the hook worker when one exists, else
// fires inline — handle()/HandleFragment callers keep the synchronous
// apply → observe ordering they always had.
func (c *Consumer) pushHook(h hookOp) {
	if c.hookQs != nil {
		c.hookQs[uint64(h.orderID)%uint64(len(c.hookQs))] <- h
		return
	}
	if h.fill {
		c.fireFill(h.orderID, h.price, h.qty)
	} else {
		c.fireCancel(h.orderID, h.reason)
	}
}

// Malformed returns the count of frames dropped by the decode
// panic-guard — the observability seam for corrupt-ring diagnostics.
func (c *Consumer) Malformed() int64 { return c.malformed.Load() }

// HandleFragment feeds one outbound-engine frame through the canonical
// decode + read-model apply + pending-resolve + hook pipeline — the
// narrow Phase-18 transport seam: the FIX gateway consumes
// aeron:ipc?alias=orders_out through its own subscription (the shm
// rings stay the REST gateway's binding) and must not fork this codec.
// Applies synchronously (unbatched) — callers get the same ordering
// they had before the drain-loop batching.
func (c *Consumer) HandleFragment(payload []byte) { c.handle(payload) }

func (c *Consumer) handle(payload []byte) {
	var ops []readModelOp
	c.collect(payload, &ops)
	for _, op := range ops {
		c.applyOp(context.Background(), op)
		c.pushHook(hookOp{
			fill:    op.kind == readModelOpFill,
			orderID: op.orderID,
			price:   op.price,
			qty:     op.qty,
			reason:  op.reason,
		})
	}
}

// collect decodes one outbound-engine frame and appends its read-model
// ops to *ops without touching the store. pending-confirm resolution
// stays inline — it is an in-memory signal that cancel waiters should
// never have to wait on a PG flush for.
func (c *Consumer) collect(payload []byte, ops *[]readModelOp) {
	// Fail-closed decode guard (Phase-13.5 Task 13.5.3.9 pen-test):
	// ipc.DecodeEvent roots a FlatBuffers accessor without a verifier —
	// a corrupt or maliciously malformed shm frame panics on slice bounds
	// inside generated accessors. Every sibling decode site
	// (marketdata/events.go, settlement/balance_consumer.go,
	// bridge/bridge.go) already recovers; this consumer must too — one
	// poisoned frame must not kill the read-model drain loop.
	defer func() {
		if r := recover(); r != nil {
			c.malformed.Add(1)
		}
	}()
	// Task 9.3.11 — the engine echoes the 64B EXCTRACE block verbatim on
	// frames answering a traced command; strip it before decode and
	// continue the trace when a tracer is bound.
	body, tsc, traced := tracing.StripAeronTrace(payload)
	if len(body) < 8 { // uoffset + minimal table — not a valid Event
		c.malformed.Add(1)
		return
	}
	var span *tracing.Span
	if traced && c.tracer != nil {
		_, span = c.tracer.Start(
			tracing.ContextWithSpanContext(context.Background(), tsc),
			"orders.consume", tracing.KindConsumer)
		defer func() {
			if span != nil {
				span.Finish()
			}
		}()
	}
	ev := ipc.DecodeEvent(body)
	if ev == nil {
		return
	}
	switch ev.TypeType() {
	case wire.EventTypeOrderCancel:
		var t flatbuffers.Table
		if !ev.Type(&t) {
			return
		}
		oc := &wire.OrderCancel{}
		oc.Init(t.Bytes, t.Pos)
		// Spec §27 R8: an engine expiry (GTD/DAY or the 90-day GTC cap)
		// must surface as EXPIRED in the read model, not CANCELLED — the
		// reason→status mapping happens at apply (applyOp/batch).
		op := readModelOp{
			kind:    readModelOpCancelReason,
			orderID: int64(oc.OrderId()),
			reason:  oc.Reason(),
		}
		if oc.Reason() == CancelReasonOcoLink {
			// Phase-14 Task 14.3.1 — OCO sibling cancellation: audit the
			// engine-driven reason so the order's history distinguishes it
			// from a user cancel (spec §6.5 terminal notice).
			op.audits = []AuditEntry{{
				OrderID:    int64(oc.OrderId()),
				AccountID:  int64(oc.AccountId()),
				Operation:  "OCO_SIBLING_CANCEL",
				FieldName:  "status",
				NewValue:   "CANCELLED",
				ModifiedBy: "engine",
			}}
		}
		*ops = append(*ops, op)
		c.pending.resolve(oc.OrderId())
		// Submit-ack gate: an unsolicited OrderCancel echo reaching a
		// pending submit is the engine's reject — resolve accepted=false.
		c.pending.resolveSubmit(oc.OrderId(), false, 0)
	case wire.EventTypeOrderAck:
		var t flatbuffers.Table
		if !ev.Type(&t) {
			return
		}
		oa := &wire.OrderAck{}
		oa.Init(t.Bytes, t.Pos)
		// Engine admission proof (ORDER_NEW WAL-committed past all gates).
		// The read-model op flips PENDING→ACTIVE even when the waiter's
		// window already closed — a late ack still tells the truth.
		*ops = append(*ops, readModelOp{
			kind:    readModelOpAck,
			orderID: int64(oa.OrderId()),
		})
		c.pending.resolveSubmit(oa.OrderId(), true, oa.WalSeq())
	case wire.EventTypeTradeFill:
		tf := ipc.EventTradeFill(ev)
		if tf == nil {
			return
		}
		qty := decimal.NewFromScaled(tf.Qty())
		px := decimal.NewFromScaled(tf.Price())
		*ops = append(*ops,
			readModelOp{kind: readModelOpFill, orderID: int64(tf.BuyOrderId()),
				price: px, qty: qty},
			readModelOp{kind: readModelOpFill, orderID: int64(tf.SellOrderId()),
				price: px, qty: qty})
		// A fill naming a pending submit is positive proof the order
		// reached a book — resolve it accepted even if its OrderAck was
		// dropped (ring backpressure counts drops; fills never lie).
		c.pending.resolveSubmit(tf.BuyOrderId(), true, 0)
		c.pending.resolveSubmit(tf.SellOrderId(), true, 0)
	case wire.EventTypeBasketResult:
		// Phase-3 Task 4 — terminal cross-shard basket outcome; project the
		// OptResult onto the migration-283 ledger row when the store
		// implements it. Stores without the ledger keep the leg fills.
		var t flatbuffers.Table
		if !ev.Type(&t) {
			return
		}
		br := &wire.BasketResult{}
		br.Init(t.Bytes, t.Pos)
		if bs, ok := c.store.(basketStore); ok {
			_ = bs.UpdateBasketResult(context.Background(),
				br.OpIdHi(), br.OpIdLo(),
				basketStatusName(br.Status()), int(br.Code()),
				int(br.LegsFilled()), int(br.LegsUnwound()),
				br.Slippage())
		}
	}
}

// basketStatusName maps the engine's OptStatus ordinals to the ledger's
// text values. Only terminal states are published (2/4/5/6).
func basketStatusName(s uint8) string {
	switch s {
	case 1:
		return "MATCHING"
	case 2:
		return "COMMITTED"
	case 3:
		return "UNWINDING"
	case 4:
		return "COMPENSATED"
	case 5:
		return "FAILED"
	case 6:
		return "REJECTED"
	default:
		return "UNKNOWN"
	}
}

// ---------------------------------------------------------------------------
// Batch rate limiter — rl:batch:{accountId}:{second} (Task 5.3.32)
// ---------------------------------------------------------------------------

// BatchRateLimiter enforces the spec §4 key
// `rl:batch:{accountId}:{second}` via INCR+EXPIRE — same primitive shape
// as the tiered limiter but a dedicated, batch-only window.
type BatchRateLimiter interface {
	// AllowBatch consumes one slot for the current second.
	AllowBatch(ctx context.Context, accountID int64) (bool, error)
}
