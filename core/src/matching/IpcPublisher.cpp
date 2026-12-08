// Task 2.3.2 — IpcPublisher: FlatBuffers Event envelopes over IpcChannel.
// Without generated flatbuffers headers the component compiles to a
// drop-everything stub (published/drops counters still move) — the build
// always provides them when flatc + runtime headers are present.

#include "matching/IpcPublisher.hpp"

#include <algorithm>

#include "ipc/IpcChannel.hpp"

namespace exch {

#ifdef EXCH_IPC_FLATBUFFERS

bool IpcPublisher::emit(flatbuffers::Offset<exc::wire::Event> ev) noexcept {
    builder_.Finish(ev);
    const uint8_t* payload = builder_.GetBufferPointer();
    const uint32_t len = static_cast<uint32_t>(builder_.GetSize());
    // Task 9.3.11 — echo the inbound EXCTRACE block on the response frame
    // when the dispatch window is armed (spec §19.12 byte contract).
    bool ok = false;
    if (trace_slot_ != nullptr && trace_slot_->armed() &&
        compose_traced_frame(*trace_slot_, payload, len, trace_stage_,
                             sizeof(trace_stage_))) {
        ok = out_ != nullptr &&
             out_->send(trace_stage_, len + kTraceBlockLen);
    } else {
        ok = out_ != nullptr && out_->send(payload, len);
    }
    builder_.Reset();  // keeps capacity — no reallocation
    if (ok) {
        ++published_;
        ++pub_seq_;
    } else {
        ++drops_;
    }
    return ok;
}

bool IpcPublisher::publish_trade(uint64_t trade_id, uint64_t buy_order_id,
                                 uint64_t sell_order_id, int64_t price_ticks,
                                 int64_t qty_units, uint64_t engine_seq,
                                 uint64_t ts_ns) noexcept {
    namespace w = exc::wire;
    const auto fill =
        w::CreateTradeFill(builder_, trade_id, buy_order_id, sell_order_id,
                           price_ticks, qty_units, engine_seq);
    const auto ev =
        w::CreateEvent(builder_, pub_seq_, ts_ns, w::EventType_TradeFill,
                       fill.Union());
    return emit(ev);
}

bool IpcPublisher::publish_order_cancel(uint64_t order_id,
                                        uint64_t account_id,
                                        uint64_t ts_ns,
                                        uint8_t reason) noexcept {
    namespace w = exc::wire;
    const auto cx = w::CreateOrderCancel(builder_, order_id, account_id,
                                         reason);
    const auto ev = w::CreateEvent(builder_, pub_seq_, ts_ns,
                                   w::EventType_OrderCancel, cx.Union());
    return emit(ev);
}

bool IpcPublisher::publish_order_ack(uint64_t order_id, uint64_t account_id, uint64_t wal_seq,
                                     uint64_t ts_ns) noexcept {
    namespace w = exc::wire;
    const auto ack = w::CreateOrderAck(builder_, order_id, account_id, wal_seq);
    const auto ev = w::CreateEvent(builder_, pub_seq_, ts_ns, w::EventType_OrderAck, ack.Union());
    return emit(ev);
}

bool IpcPublisher::publish_book_snapshot(const OrderBook& book,
                                         uint32_t instrument_id,
                                         uint64_t ts_ns) noexcept {
    namespace w = exc::wire;
    // Phase-08 Task 8.3.3 — cap the wire frame at the L2 contract depth
    // (spec §10.2: "Top 20 price levels per side"). The book itself keeps
    // up to kMaxLevels; serializing all of them produced frames far past
    // the shm ring's slot payload, so every deep-book snapshot was dropped
    // at emit() (drops_++) — plus the serialization itself was O(depth)
    // per book change on the matching thread. Top-20 is what the Go
    // conflator keeps internally anyway (internal/marketdata/l2.go).
    //
    // Phase-16 Tasks 16.3.11/16.3.13 — pegged orders and flag-hidden
    // (dark) orders never reach the public L2 stream: a level emits only
    // its VISIBLE aggregate and a level with zero visible members is
    // omitted entirely (neither qty nor order_count may leak). The
    // visible_* aggregates are maintained incrementally by OrderBook on
    // every mutation, so emission is O(levels) — no per-order chain walk
    // on the matching thread (Phase-02.5 soak: the walk was ~85µs/emit on
    // a deep book).
    uint32_t nb = 0, na = 0;
    for (uint32_t i = 0;
         i < book.bid_count() && nb < kWireDepthLevels; ++i) {
        const PriceLevel* l = book.level(Side::BUY, i);
        if (l == nullptr) break;
        if (l->visible_count == 0) continue;
        level_off_[nb++] = w::CreatePriceLevel(builder_, l->price_ticks, l->visible_qty_units,
                                               static_cast<int32_t>(l->visible_count));
    }
    for (uint32_t i = 0;
         i < book.ask_count() && na < kWireDepthLevels; ++i) {
        const PriceLevel* l = book.level(Side::SELL, i);
        if (l == nullptr) break;
        if (l->visible_count == 0) continue;
        level_off_[OrderBook::kMaxLevels + na++] = w::CreatePriceLevel(
            builder_, l->price_ticks, l->visible_qty_units, static_cast<int32_t>(l->visible_count));
    }
    const auto bids =
        builder_.CreateVector(level_off_, static_cast<size_t>(nb));
    const auto asks = builder_.CreateVector(level_off_ + OrderBook::kMaxLevels,
                                            static_cast<size_t>(na));
    const auto snap = w::CreateBookSnapshot(builder_, instrument_id,
                                            book.book_seq(), bids, asks);
    const auto ev = w::CreateEvent(builder_, pub_seq_, ts_ns,
                                   w::EventType_BookSnapshot, snap.Union());
    return emit(ev);
}

bool IpcPublisher::publish_auction_event(uint32_t instrument_id,
                                         uint64_t auction_id, uint8_t phase,
                                         uint8_t signal,
                                         int64_t indicative_price,
                                         int64_t indicative_qty,
                                         int64_t imbalance,
                                         int64_t deadline_ns,
                                         int64_t cleared_qty,
                                         uint64_t ts_ns) noexcept {
    namespace w = exc::wire;
    const auto ae = w::CreateAuctionEvent(
        builder_, instrument_id, auction_id, phase, signal, indicative_price,
        indicative_qty, imbalance, deadline_ns, cleared_qty);
    const auto ev = w::CreateEvent(builder_, pub_seq_, ts_ns,
                                   w::EventType_AuctionEvent, ae.Union());
    return emit(ev);
}

bool IpcPublisher::publish_basket_result(uint64_t op_hi, uint64_t op_lo,
                                         uint64_t account_id, uint8_t status,
                                         uint8_t code, uint8_t leg_count,
                                         uint8_t legs_filled,
                                         uint8_t legs_unwound,
                                         int64_t slippage_ticks,
                                         uint64_t duration_ns,
                                         uint64_t ts_ns) noexcept {
    namespace w = exc::wire;
    const auto br = w::CreateBasketResult(
        builder_, op_hi, op_lo, account_id, status, code, leg_count,
        legs_filled, legs_unwound, slippage_ticks, duration_ns);
    const auto ev = w::CreateEvent(builder_, pub_seq_, ts_ns,
                                   w::EventType_BasketResult, br.Union());
    return emit(ev);
}

#else  // !EXCH_IPC_FLATBUFFERS — degraded stub

bool IpcPublisher::publish_trade(uint64_t, uint64_t, uint64_t, int64_t,
                                 int64_t, uint64_t, uint64_t) noexcept {
    ++drops_;
    return false;
}
bool IpcPublisher::publish_order_cancel(uint64_t, uint64_t,
                                        uint64_t, uint8_t) noexcept {
    ++drops_;
    return false;
}
bool IpcPublisher::publish_order_ack(uint64_t, uint64_t, uint64_t, uint64_t) noexcept {
    ++drops_;
    return false;
}
bool IpcPublisher::publish_book_snapshot(const OrderBook&, uint32_t,
                                         uint64_t) noexcept {
    ++drops_;
    return false;
}
bool IpcPublisher::publish_auction_event(uint32_t, uint64_t, uint8_t,
                                         uint8_t, int64_t, int64_t, int64_t,
                                         int64_t, int64_t,
                                         uint64_t) noexcept {
    ++drops_;
    return false;
}
bool IpcPublisher::publish_basket_result(uint64_t, uint64_t, uint64_t,
                                         uint8_t, uint8_t, uint8_t, uint8_t,
                                         uint8_t, int64_t, uint64_t,
                                         uint64_t) noexcept {
    ++drops_;
    return false;
}

#endif

}  // namespace exch
