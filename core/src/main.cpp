// matching_engine — one process per shard (DESIGN.md: dedicated bare metal,
// single matching thread per shard). Task 1.3.1 scaffold + Task 2.3.7/2.3.19
// wiring: argv -> shm IPC channels -> WAL -> order pool/book -> engine ->
// EnginePump -> EngineLoop (watchdog armed) -> SIGTERM-driven idle loop.
//
// argv: matching_engine [-shard <n>] [-ipc-base <name>] [-wal-dir <dir>]
//                       [-poison-log <path>] [-idle-sleep-ns <ns>]
//                       [-tick-interval-ns <ns>]

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "book/Order.hpp"
#include "book/OrderBook.hpp"
#include "degradation/ModeManager.hpp"
#include "election/LeaderElection.hpp"
#include "health/HealthChecker.hpp"
#include "ipc/AeronChannel.hpp"
#include "ipc/CtlDemux.hpp"
#include "ipc/EnginePump.hpp"
#include "ipc/SdNotify.hpp"
#include "ipc/L3Publisher.hpp"
#include "ipc/SharedMemChannel.hpp"
#include "matching/CrossShardCoordinator.hpp"
#include "matching/EngineLoop.hpp"
#include "matching/ImpliedMatcher.hpp"
#include "matching/IpcPublisher.hpp"
#include "matching/MatchingEngine.hpp"
#include "matching/OptimisticShardCoordinator.hpp"
#include "matching/WalWriter.hpp"
#include "recovery/RecoveryManager.hpp"
#include "recovery/SnapshotManager.hpp"
#include "recovery/SnapshotStore.hpp"
#include "redis/RespClient.hpp"
#include "risk/AccountStateCache.hpp"
#include "risk/BilateralCreditMatrix.h"
#include "risk/CrossShardMarginCoordinator.h"
#include "risk/EngineRiskAdapter.hpp"
#include "risk/InstrumentFeed.hpp"
#include "risk/InstrumentFeedRefresher.hpp"
#include "risk/PriceOracleFeed.hpp"
#include "risk/PreTradeChecker.hpp"
#include "risk/SanctionsCache.hpp"
#include "risk/SuspensionFlags.hpp"
#include "risk/SuspensionRefresher.hpp"
#include "utils/MemoryPool.hpp"
#include "utils/TimeUtils.hpp"
#include "wal/Wal.hpp"

namespace {

std::atomic<bool> g_stop{false};

void on_term_sig(int /*sig*/) { g_stop.store(true, std::memory_order_release); }

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [-shard <n>] [-ipc-base <name>] [-wal-dir <dir>]\n"
                 "          [-wal-direct-io]\n"
                 "          [-poison-log <path>] [-idle-sleep-ns <ns>]\n"
                 "          [-tick-interval-ns <ns>]\n"
                 "          [-instrument-id <n>] [-dev-all-accounts]\n"
                 "          [-snap-dir <dir>] [-snapshot-trades <n>]\n"
                 "          [-snapshot-interval-s <s>] [-follower]\n"
                 "          [-report-log <path>]\n"
                 "          [-redis <host:port>] [-halt-poll-ms <ms>]\n"
                 "          [-accounts-poll-ms <ms>]\n"
                 "          [-symbol <SYM>] [-feed-poll-ms <ms>]\n"
                 "          [-curve <id1,id2,...>] [-curve-symbols <s1,s2,...>]\n"
                 "          [-implied-link <out>:<s0>:<i0>:<r0>:<s1>:<i1>:<r1>]\n"
                 "          [-xshard-ctl] [-margin-ctl] [-margin-instrument <id>]\n",
                 argv0);
}

// Dev/soak account provider (Phase-02.5): every account reads ACTIVE with
// effectively unlimited balance, ECP category and T2 KYC. Wired ONLY under
// the explicit -dev-all-accounts flag — production boots fail closed on an
// unbound account store (spec §2.7), which remains the default.
class DevAccountState final : public exch::IAccountState {
public:
    [[nodiscard]] exch::AccountStatus status(
        uint64_t /*account_id*/) const noexcept override {
        return exch::AccountStatus::ACTIVE;
    }
    [[nodiscard]] int64_t available_balance(
        uint64_t /*account_id*/, uint64_t /*instrument_id*/,
        exch::BalanceUnit /*unit*/) const noexcept override {
        return INT64_MAX / 4;
    }
    [[nodiscard]] uint32_t open_position_count(
        uint64_t /*account_id*/) const noexcept override {
        return 0;
    }
    [[nodiscard]] exch::StpMode default_stp_mode(
        uint64_t /*account_id*/) const noexcept override {
        // kStpModeUnset (0xFF) is a deliberate out-of-domain sentinel —
        // resolve_stp_mode() treats it as "no account default".
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        return static_cast<exch::StpMode>(exch::kStpModeUnset);
    }
    [[nodiscard]] exch::ClientCategory client_category(
        uint64_t /*account_id*/) const noexcept override {
        return exch::ClientCategory::ELIGIBLE_COUNTERPARTY;
    }
    [[nodiscard]] exch::KycTier kyc_tier(
        uint64_t /*account_id*/) const noexcept override {
        return exch::KycTier::T2;
    }
};

// Snapshot cadence binding (Phase-02.5 soak finding): the engine's
// on_time_tick tail invokes the hook on the matching thread; the closure
// feeds SnapshotStore::maybe_snapshot the WAL tail cursor + the trades
// delta since the previous tick. Book serialization runs between events
// only when the cadence threshold is met — steady-state cost is two
// compares per tick.
struct SnapshotCtx {
    exch::SnapshotStore* store;
    exch::OrderBook* book;
    exch::Wal* wal;
    exch::SnapshotManager* mgr;   // Task 4.3.1 — PG persist notify + WAL trim
    uint32_t instrument_id;
    uint64_t last_trades = 0;
    bool store_failed = false;
    bool serialize_failed = false;
    // Live pointer into the engine's trade-id stream (bound shared counter on
    // curve shards) — the v2 snapshot counters trailer captures it so the
    // next generation reseeds next_trade_id even when replay is empty.
    const uint64_t* tid_stream = nullptr;
    // Aux exporter — the engine's side tables ride the v3 snapshot block
    // (pending stops / expiry heap / iceberg / OCO / peg). nullptr on tests
    // and book-only harnesses keeps the v2 blob shape.
    exch::MatchingEngine* engine = nullptr;
};

void on_snapshot_tick(void* raw, uint64_t now_ns,
                      uint64_t trades_emitted) noexcept {
    auto* c = static_cast<SnapshotCtx*>(raw);
    const uint64_t delta = trades_emitted - c->last_trades;
    c->last_trades = trades_emitted;
    // Aux export only when the cadence will fire — the export allocates, so
    // it must not run on every tick. A failed export SKIPS the snapshot:
    // storing a v2 blob (or a partial aux) while covered WAL gets trimmed
    // would silently lose pending conditionals — retry next window.
    exch::SnapshotAuxState aux;
    const exch::SnapshotAuxState* auxp = nullptr;
    bool aux_ok = true;
    if (c->engine != nullptr &&
        c->store->would_snapshot(now_ns, delta)) {
        aux_ok = c->engine->export_aux_state(aux);
        if (!aux_ok && !c->serialize_failed) {
            c->serialize_failed = true;
            std::fprintf(stderr,
                         "snapshot aux export failed — cadence retry "
                         "pending\n");
        }
        if (aux_ok) auxp = &aux;
    }
    const exch::SnapshotOutcome oc =
        aux_ok ? c->store->maybe_snapshot(
                     *c->book, c->instrument_id, c->wal->tail_seq(), now_ns,
                     delta, c->tid_stream != nullptr ? *c->tid_stream : 0,
                     auxp)
               : exch::SnapshotOutcome::SerializeFailed;
    // Task 4.3.1: a stored snapshot is handed to the Go recovery service
    // (compact SnapReadyMsg on the shm ring — the file is the transport),
    // and confirmed snapshots trim sealed WAL segments. Both are cold-path,
    // non-blocking, and their failures degrade safely (dir scan catches
    // missed notifies; un-acked WAL simply stays untrimmed).
    if (oc == exch::SnapshotOutcome::Taken && c->mgr != nullptr) {
        (void)c->mgr->notify_stored(c->instrument_id,
                                    c->store->last_snapshot_seq());
    }
    if (c->mgr != nullptr) {
        c->mgr->poll_acks(*c->wal);
    }
    // Snapshot failure must not kill the matching loop (journaling is the
    // durability guarantee; the snapshot is a recovery accelerator) — but a
    // persistent failure MUST be observable: report on the transition only,
    // the next cadence window retries.
    if (oc == exch::SnapshotOutcome::StoreFailed && !c->store_failed) {
        std::fprintf(stderr, "snapshot store failed — cadence retry pending\n");
    }
    if (oc == exch::SnapshotOutcome::SerializeFailed && !c->serialize_failed) {
        std::fprintf(stderr,
                     "snapshot serialize failed — book exceeds encodable "
                     "shape; recovery degrades to full replay\n");
    }
    c->store_failed = oc == exch::SnapshotOutcome::StoreFailed;
    c->serialize_failed = oc == exch::SnapshotOutcome::SerializeFailed;
}

bool parse_u32(const char* s, uint32_t* out) {
    if (s == nullptr || *s == '\0' || *s == '-') return false;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v > 0xFFFFul) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

bool parse_i64(const char* s, int64_t* out) {
    if (s == nullptr || *s == '\0') return false;
    char* end = nullptr;
    const long long v = std::strtoll(s, &end, 10);
    if (end == s || *end != '\0') return false;
    *out = static_cast<int64_t>(v);
    return true;
}

// Structured alert line — sink for EnginePump/EngineLoop reports.
void stderr_alert(void* /*ctx*/, const char* code, const char* detail) {
    std::fprintf(stderr, "[P1] %s: %s\n", code, detail != nullptr ? detail : "");
}

// Poison-pill quarantine log (Task 2.3.19): one hex line per rejected frame,
// append mode. ctx is a FILE* (nullptr => stderr fallback inside the fn).
void file_poison_sink(void* ctx, const uint8_t* data, uint32_t len, const char* why) {
    std::FILE* f = static_cast<std::FILE*>(ctx != nullptr ? ctx : stderr);
    const uint32_t n = len < 64 ? len : 64;
    std::fprintf(f, "poison len=%u why=%s head=", len, why != nullptr ? why : "?");
    for (uint32_t i = 0; i < n; ++i) std::fprintf(f, "%02x", data[i]);
    std::fprintf(f, "\n");
    std::fflush(f);
}

// Comma-split helper for -curve lists (no heap churn beyond the result).
std::vector<std::string> split_csv(const char* s) {
    std::vector<std::string> out;
    if (s == nullptr) return out;
    std::string cur;
    for (const char* p = s; ; ++p) {
        if (*p == ',' || *p == '\0') {
            out.push_back(cur);
            cur.clear();
            if (*p == '\0') break;
        } else {
            cur += *p;
        }
    }
    return out;
}

// Task 22.3.12 curve shard — one extra co-located instrument slot. All
// members live on the heap (std::deque of unique_ptr): books bind their
// Instrument by pointer, engines hold pointers into bindings/feeds/ctxs —
// nothing may move after bind.
struct CurveSlot {
    exch::Instrument ins{};
    std::string symbol;
    std::unique_ptr<exch::OrderBook> book;
    std::unique_ptr<exch::MatchingEngine> engine;
    exch::EngineRiskBinding risk_binding{};
    exch::InstrumentFeed instr_feed;
    exch::PriceOracleFeed oracle_feed;
    SnapshotCtx snap_ctx{};
    std::unique_ptr<exch::RespClient> feed_redis;
    std::unique_ptr<exch::InstrumentFeedRefresher> feed_refresh;
    std::unique_ptr<exch::RespClient> oracle_redis;
    std::unique_ptr<exch::PriceOracleFeedRefresher> oracle_refresh;
    std::unique_ptr<std::atomic<bool>> feed_stop;
    std::unique_ptr<std::atomic<bool>> oracle_stop;
    std::thread feed_thread;
    std::thread oracle_thread;
};

// Watchdog STALL/WARN report — runs on the watchdog thread, so it must not
// touch the WAL or the book (single-writer ownership, wal/Wal.hpp). It only
// emits the operational alert; the L0 response (dirty-flush -> lease release
// -> halt for hot-standby promotion, Task 2.3.19) is wired by the supervisor
// facing this line — systemd sd_notify("WATCHDOG=1") petting goes through the
// service unit rather than this non-systemd build.
void watchdog_report(void* /*ctx*/, exch::Watchdog::Level level, int64_t stale_ns, uint64_t beat) {
    std::fprintf(stderr, "[%s] ENGINE_%s stale_ns=%" PRId64 " beat=%" PRIu64 "\n",
                 level == exch::Watchdog::Level::Stall ? "P0" : "P1",
                 exch::Watchdog::level_name(level), stale_ns, beat);
}

// --- IMP-PLAN Phase-3 Task 4 — basket leg executors ---------------------------
//
// Synthetic leg orders flow through the SAME ingress the pump binds
// (curve-aware when -curve is set), so admission/risk/matching semantics are
// identical to client flow — the coordinator only decides WHEN to inject.
// Match fills are captured synchronously through MatchingEngine's
// fill-observer seam (armed per call — single matching thread).

struct BasketExecCtx {
    exch::IEngineIngress* ingress = nullptr;
    exch::MemoryPool<exch::Order>* orders = nullptr;
    uint64_t gl_posts = 0;                  // audit counter
    // Fill capture — armed only inside basket_match_exec/unwind_exec.
    uint64_t cap_order_id = 0;
    int64_t cap_qty = 0;
    int64_t cap_px_qty = 0;  // Σ(price_ticks·qty) -> VWAP numerator
    bool armed = false;
    uint64_t unwind_seq = 0;  // synthetic order ids for unwind legs
    // (op.lo, leg_index) -> leg descriptors. The coordinator's unwind
    // callback does not carry side/instrument — recover it here. Seeded at
    // match time; re-seeded from WAL OPT_FILL payloads at boot recovery.
    struct LegRec {
        uint64_t op_hi;
        uint64_t op_lo;
        uint8_t leg_idx;
        uint32_t instrument_id;
        uint8_t side;
        uint64_t order_id;
        uint64_t account_id;
    };
    LegRec legs[512]{};
    uint32_t legs_n = 0;
};

void basket_fill_observe(void* vctx, uint64_t taker_order_id,
                         int64_t price_ticks, int64_t qty_units) noexcept {
    auto* c = static_cast<BasketExecCtx*>(vctx);
    if (c->armed && taker_order_id == c->cap_order_id) {
        c->cap_qty += qty_units;
        c->cap_px_qty += price_ticks * qty_units;
    }
}

void basket_remember_leg(BasketExecCtx* c, uint64_t op_hi, uint64_t op_lo,
                         uint8_t leg_idx, uint32_t instrument_id,
                         uint8_t side, uint64_t order_id,
                         uint64_t account_id) noexcept {
    for (uint32_t i = 0; i < c->legs_n; ++i) {
        if (c->legs[i].op_hi == op_hi && c->legs[i].op_lo == op_lo &&
            c->legs[i].leg_idx == leg_idx) {
            return;  // already known (retry dedup)
        }
    }
    if (c->legs_n >= 512) {
        std::fprintf(stderr, "[P1] BASKET_LEG_TABLE_FULL op=%llu:%llu\n",
                     (unsigned long long)op_hi, (unsigned long long)op_lo);
        return;
    }
    c->legs[c->legs_n++] = BasketExecCtx::LegRec{
        op_hi, op_lo, leg_idx, instrument_id, side, order_id, account_id};
}

// OptMatchExec: inject the leg as a fill-now order. limit_price>0 -> IOC
// LIMIT (walk bound); 0 -> MARKET. The wire body carries op_id + leg_index —
// remember the leg BEFORE executing so a same-tick unwind can resolve its
// side/instrument. Returns units filled; *vwap gets the VWAP (ticks).
int64_t basket_match_exec(void* vctx, const exch::OptTryMatchBody& leg,
                          int64_t* vwap_ticks) noexcept {
    auto* c = static_cast<BasketExecCtx*>(vctx);
    if (c->ingress == nullptr || c->orders == nullptr) return 0;
    exch::Order* o = c->orders->alloc();
    if (o == nullptr) {
        std::fprintf(stderr, "[P1] BASKET_ORDER_POOL_EXHAUSTED leg_order=%llu\n",
                     (unsigned long long)leg.order_id);
        return 0;
    }
    *o = exch::Order{};
    o->id = leg.order_id;
    o->account_id = leg.account_id;
    o->side = leg.side == 0 ? exch::Side::BUY : exch::Side::SELL;
    o->type = leg.limit_price_ticks > 0 ? exch::OrderType::LIMIT
                                        : exch::OrderType::MARKET;
    o->tif = exch::TimeInForce::IOC;
    o->stp_mode = exch::StpMode::CANCEL_NEWEST;
    o->price_ticks = leg.limit_price_ticks;
    o->qty_units = leg.qty_units;
    o->filled_qty_units = 0;
    o->quantity = exch::Decimal::from_mantissa(leg.qty_units);
    o->timestamp_ns = exch::now_ns();

    exch::OrderAux aux{};
    aux.instrument_id = leg.instrument_id;

    basket_remember_leg(c, leg.op_hi, leg.op_lo,
                        static_cast<uint8_t>(leg.leg_index),
                        leg.instrument_id, leg.side, leg.order_id,
                        leg.account_id);

    c->cap_order_id = leg.order_id;
    c->cap_qty = 0;
    c->cap_px_qty = 0;
    c->armed = true;
    c->ingress->on_order_received_ex(o, aux);
    c->armed = false;

    const int64_t filled = c->cap_qty;
    if (vwap_ticks != nullptr && filled > 0) {
        *vwap_ticks = c->cap_px_qty / filled;
    }
    if (filled < 0) {  // defensive — capture arithmetic cannot produce <0
        std::fprintf(stderr, "[P1] BASKET_FILL_CAPTURE_BAD leg_order=%llu\n",
                     (unsigned long long)leg.order_id);
        return 0;
    }
    return filled;
}

// OptUnwindExec: liquidate qty_units of a previously filled leg — a MARKET
// order on the opposite side (no rest risk), attributed to the ORIGINAL
// leg account. Side/instrument/account come from the ctx leg table seeded
// at match time / boot recovery. Returns units unwound (0 = failed; the
// coordinator treats 0 as unconfirmed -> op escalates Failed, loud).
int64_t basket_unwind_exec(void* vctx, exch::BasketOpId op_id,
                           uint32_t leg_index, int64_t qty_units,
                           int64_t* vwap_ticks) noexcept {
    auto* c = static_cast<BasketExecCtx*>(vctx);
    if (c->ingress == nullptr || c->orders == nullptr || qty_units <= 0) {
        return 0;
    }
    const BasketExecCtx::LegRec* rec = nullptr;
    for (uint32_t i = 0; i < c->legs_n; ++i) {
        if (c->legs[i].op_hi == op_id.hi && c->legs[i].op_lo == op_id.lo &&
            c->legs[i].leg_idx == leg_index) {
            rec = &c->legs[i];
            break;
        }
    }
    if (rec == nullptr) {
        // Leg unknown on this shard — fail closed (loud orphan path).
        std::fprintf(stderr,
                     "[P1] BASKET_UNWIND_NO_LEG op_lo=%llu leg=%u\n",
                     (unsigned long long)op_id.lo, leg_index);
        return 0;
    }
    exch::Order* o = c->orders->alloc();
    if (o == nullptr) {
        std::fprintf(stderr, "[P1] BASKET_ORDER_POOL_EXHAUSTED unwind\n");
        return 0;
    }
    *o = exch::Order{};
    o->id = 0x8000'0000'0000'0000ULL | (++c->unwind_seq);  // synthetic id space
    o->account_id = rec->account_id;  // unwind fills attribute to the
                                    // original leg account — settlement
                                    // sees a real position-reducing trade
    o->side = rec->side == 0 ? exch::Side::SELL : exch::Side::BUY;  // reverse
    o->type = exch::OrderType::MARKET;
    o->tif = exch::TimeInForce::IOC;
    o->price_ticks = 0;
    o->qty_units = qty_units;
    o->filled_qty_units = 0;
    o->quantity = exch::Decimal::from_mantissa(qty_units);
    o->timestamp_ns = exch::now_ns();

    exch::OrderAux aux{};
    aux.instrument_id = rec->instrument_id;

    c->cap_order_id = o->id;
    c->cap_qty = 0;
    c->cap_px_qty = 0;
    c->armed = true;
    c->ingress->on_order_received_ex(o, aux);
    c->armed = false;

    const int64_t filled = c->cap_qty;
    if (vwap_ticks != nullptr && filled > 0) {
        *vwap_ticks = c->cap_px_qty / filled;
    }
    if (filled < qty_units) {
        // Partial unwind -> residual stays open; the coordinator's ZeroOrphan
        // accounting counts it as an open fill (observable, never silent).
        std::fprintf(stderr,
                     "[P1] BASKET_UNWIND_PARTIAL op_lo=%llu leg=%u "
                     "want=%lld got=%lld\n",
                     (unsigned long long)op_id.lo, leg_index,
                     (long long)qty_units, (long long)filled);
    }
    return filled;
}

// OptGlSink — the coordinator hands us the 5010_CROSS_SHARD_EXECUTION_DIFF
// record (signed unwind slippage, spec §2.2a/§13.5). Durable double-entry
// posting is Phase-03 Task 3.3.6's seam; until that consumer binds, emit
// the record verbatim on stderr as the audit line of record — loud, never
// dropped silently.
void basket_gl_sink(void* vctx,
                    const exch::CrossShardGlPosting& p) noexcept {
    auto* c = static_cast<BasketExecCtx*>(vctx);
    ++c->gl_posts;
    std::fprintf(stderr,
                 "[GL] CROSS_SHARD_EXECUTION_DIFF op=%llu:%llu account=%s "
                 "amount_ticks=%lld reason=%u ts=%llu\n",
                 (unsigned long long)p.op_id.hi,
                 (unsigned long long)p.op_id.lo, p.account,
                 (long long)p.amount_ticks,
                 static_cast<unsigned>(p.reason),
                 (unsigned long long)p.ts_ns);
}

// 2PC balance-provider ctx: which IAccountState + which instrument's QUOTE
// ccy anchors the opaque amount_units reservation currency.
struct TwoPcBalanceCtx {
    exch::IAccountState* accounts = nullptr;
    uint32_t instrument_id = 0;
};
int64_t two_pc_balance(void* v, uint64_t account_id) noexcept {
    auto* bc = static_cast<TwoPcBalanceCtx*>(v);
    if (bc->accounts == nullptr) return -1;
    return bc->accounts->available_balance(account_id, bc->instrument_id,
                                           exch::BalanceUnit::QUOTE);
}
void basket_leg_audit(void* /*ctx*/,
                      const exch::BasketLegNotice& n) noexcept {
    static const char* kEv[] = {"", "RESERVED", "ACTIVATED", "RELEASED",
                                "RESTITUTED"};
    const char* ev = n.event < 5 ? kEv[n.event] : "?";
    std::fprintf(stderr,
                 "[2PC] op=%llu:%llu leg=%u shard=%u order=%llu event=%s "
                 "amount=%lld reason=%u\n",
                 (unsigned long long)n.op_id.hi,
                 (unsigned long long)n.op_id.lo, n.leg_index, n.shard_id,
                 (unsigned long long)n.order_id, ev,
                 (long long)n.amount, static_cast<unsigned>(n.reason));
}

// IMarginCheck adapter over the cross-shard margin coordinator (Task
// 2.3.12, spec §13.1 layered budget). passes(): refresh the account's
// local-headroom store, evaluate usable = local - hosted + granted; on
// shortfall request a slice and bounded-wait for the ACK inside the 500µs
// soft budget. Fallback/HardTimeout/Denied all fail closed.
class XShardMarginCheck final : public exch::IMarginCheck {
public:
    XShardMarginCheck(exch::CrossShardMarginCoordinator* coord,
                      uint32_t margin_instrument_id) noexcept
        : coord_(coord), margin_instrument_id_(margin_instrument_id) {}

    [[nodiscard]] bool passes(const exch::Order& order,
                              const exch::Instrument& instrument,
                              const exch::IAccountState& accounts,
                              int64_t notional_units) const noexcept override {
        if (coord_ == nullptr || notional_units <= 0) {
            // Coordinator unbound or unpriceable -> the Phase-2 stub math
            // still applies upstream; here fail closed per §2.7.
            return false;
        }
        const int64_t headroom = accounts.available_balance(
            order.account_id, margin_instrument_id_,
            exch::BalanceUnit::QUOTE);
        coord_->set_local_headroom(order.account_id, headroom < 0 ? 0 : headroom);
        const exch::MarginCheck chk =
            coord_->evaluate(order.account_id, notional_units);
        if (chk.covered) return true;
        if (chk.shortfall <= 0) return false;
        const uint64_t rid = coord_->begin_reserve(
            order.account_id, instrument.instrument_id, chk.shortfall,
            /*expires_at_ns=*/0, /*needs_correlation_offset=*/false,
            exch::kMarginCoordinatorPicks, order.id);
        if (rid == 0) return false;
        return coord_->resolve_wait(rid) == exch::MarginResolve::Granted;
    }

private:
    exch::CrossShardMarginCoordinator* coord_;
    uint32_t margin_instrument_id_;
};

}  // namespace

int main(int argc, char** argv) {
    uint32_t shard = 0;
    uint32_t instrument_id = 7;  // served book instrument (dev soak default)
    std::string ipc_base{exch::SharedMemChannel::kDefaultBase};
    std::string wal_dir = "wal";
    bool wal_direct = false;  // -wal-direct-io: O_DIRECT block flushing
    std::string poison_path = "poison_pill.log";
    int64_t idle_sleep_ns = 0;
    int64_t tick_interval_ns = 0;  // 0 -> EngineLoopConfig default (1ms)
    bool dev_all_accounts = false;
    std::string snap_dir = "snapshots";
    uint32_t snapshot_trades = 0;      // 0 -> SnapshotPolicy default
    uint32_t snapshot_interval_s = 0;  // 0 -> SnapshotPolicy default
    bool follower = false;             // warm standby: skip snapshot/replay
    // recovery_reports JSONL sink (migration 065; the Go wal-recovery CLI's
    // persist-reports drains it into PostgreSQL — the core never speaks PG).
    std::string report_log;
    // Phase-11 kill-switch (Tasks 11.3.4/11.3.8/11.3.12): `-redis` binds
    // the halt-flag lattice to a control-path Redis poll; absent = the
    // suspension seam stays unbound and enforcement lives on the Go
    // admission gates only.
    std::string redis_addr;
    uint32_t halt_poll_ms = 50;        // Redis halt:* refresh cadence
    uint32_t accounts_poll_ms = 1000;  // Redis account:state refresh cadence
    // Phase-15 (Tasks 15.3.3/15.3.4/15.3.6/15.3.10): `-symbol` names the
    // served instrument for the per-symbol control keys
    // (instrument:status/auction:{symbol}); with -redis it binds the
    // InstrumentFeed — the matching thread then enforces lifecycle status,
    // 24/5 market hours and the reopening CALL armed key. Without -symbol
    // the feed stays unbound and enforcement lives on the Go gates only
    // (same unwired-seam convention as the halt lattice).
    std::string symbol;
    uint32_t feed_poll_ms = 250;       // control-key refresh cadence
    // Phase-22 Task 22.3.12: `-curve` co-locates N instrument books on
    // this shard's matching thread behind a shared ImpliedMatcher +
    // CurveIngress router. ids[0] is the primary (uses -instrument-id's
    // book/engine objects); entries 1..N build CurveSlots. `-symbols`
    // may carry the parallel symbol list for per-slot control feeds;
    // `-implied-link` registers one two-leg link per flag.
    std::vector<uint32_t> curve_ids;
    std::vector<std::string> curve_symbols;
    std::vector<std::string> implied_link_specs;
    // IMP-PLAN Phase-3 Task 4 — cross-shard ctl surfaces (Aeron IPC pair).
    // -xshard-ctl: basket 2PC + optimistic coordinators share one Aeron
    // channel pair via CtlDemux (xshard_ctl_{in,out}_{shard} streams
    // 1201/1202). -margin-ctl: the cross-shard margin coordinator rides the
    // margin_ctl_{in,out}_{shard} convention services/risk uses. Both
    // require a running Aeron media driver; absent either flag the
    // protocols stay unbound (BasketSubmit fails closed at dispatch).
    bool xshard_ctl = false;
    bool margin_ctl = false;
    // Reserve/headroom unit anchor: balances resolve in the QUOTE ccy of
    // this instrument. Default = the shard's primary -instrument-id (a USD-
    // quoted pair => the conventional USD settlement margin).
    uint32_t margin_instrument_id = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-shard") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &shard)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-ipc-base") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            ipc_base = argv[i];
        } else if (std::strcmp(argv[i], "-wal-dir") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            wal_dir = argv[i];
        } else if (std::strcmp(argv[i], "-wal-direct-io") == 0) {
            // Spec Phase-01 Task 1.3.6 production mode: O_DIRECT staged
            // block flushing bypasses the page cache — mmap+fsync mode pays
            // dirty-writeback cliffs inside fsync on the matching thread
            // (observed 10-110ms stalls under a 50k/s soak probe). The WAL
            // falls back to buffered pwrite on filesystems that reject
            // O_DIRECT.
            wal_direct = true;
        } else if (std::strcmp(argv[i], "-poison-log") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            poison_path = argv[i];
        } else if (std::strcmp(argv[i], "-idle-sleep-ns") == 0) {
            ++i;
            if (i >= argc || !parse_i64(argv[i], &idle_sleep_ns)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-tick-interval-ns") == 0) {
            // Dev-stack knob: the 1ms default stamps a TIME_TICK WAL entry
            // every tick (durable engine clock for GTD/DAY replay). Each
            // append outlives the 1ms flush window, so tick cadence IS the
            // fsync cadence (~1k flushes/s/shard ≈ MB/s of aligned writes
            // per engine). Coarser ticks trade expiry/auction sweep
            // granularity for disk — nothing semantic changes below ~50ms.
            ++i;
            if (i >= argc || !parse_i64(argv[i], &tick_interval_ns) || tick_interval_ns <= 0) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-instrument-id") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &instrument_id)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-snap-dir") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            snap_dir = argv[i];
        } else if (std::strcmp(argv[i], "-snapshot-trades") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &snapshot_trades)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-snapshot-interval-s") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &snapshot_interval_s)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-dev-all-accounts") == 0) {
            dev_all_accounts = true;
        } else if (std::strcmp(argv[i], "-follower") == 0) {
            follower = true;
        } else if (std::strcmp(argv[i], "-report-log") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            report_log = argv[i];
        } else if (std::strcmp(argv[i], "-redis") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            redis_addr = argv[i];
        } else if (std::strcmp(argv[i], "-halt-poll-ms") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &halt_poll_ms)) {
                usage(argv[0]);
                return 2;
            }
            if (halt_poll_ms == 0) halt_poll_ms = 50;
        } else if (std::strcmp(argv[i], "-accounts-poll-ms") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &accounts_poll_ms)) {
                usage(argv[0]);
                return 2;
            }
            if (accounts_poll_ms == 0) accounts_poll_ms = 1000;
        } else if (std::strcmp(argv[i], "-symbol") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            symbol = argv[i];
        } else if (std::strcmp(argv[i], "-feed-poll-ms") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &feed_poll_ms)) {
                usage(argv[0]);
                return 2;
            }
            if (feed_poll_ms == 0) feed_poll_ms = 250;
        } else if (std::strcmp(argv[i], "-curve") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            for (const std::string& tok : split_csv(argv[i])) {
                uint32_t id = 0;
                if (!parse_u32(tok.c_str(), &id) || id == 0) {
                    std::fprintf(stderr,
                                 "FATAL: -curve element '%s' is not a "
                                 "valid instrument id\n", tok.c_str());
                    return 2;
                }
                curve_ids.push_back(id);
            }
        } else if (std::strcmp(argv[i], "-curve-symbols") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            curve_symbols = split_csv(argv[i]);
        } else if (std::strcmp(argv[i], "-implied-link") == 0) {
            ++i;
            if (i >= argc) {
                usage(argv[0]);
                return 2;
            }
            implied_link_specs.push_back(argv[i]);
        } else if (std::strcmp(argv[i], "-xshard-ctl") == 0) {
            xshard_ctl = true;
        } else if (std::strcmp(argv[i], "-margin-ctl") == 0) {
            margin_ctl = true;
        } else if (std::strcmp(argv[i], "-margin-instrument") == 0) {
            ++i;
            if (i >= argc || !parse_u32(argv[i], &margin_instrument_id)) {
                usage(argv[0]);
                return 2;
            }
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    // --- Single-writer shard lock (Task 4.5.3.1 chaos finding, spec §2.7) ---
    // Two engine processes on the same shard WAL dir / shm rings would
    // dual-write the journal (neither shm_open nor Wal::open carried an
    // exclusivity guard — second-instance startup was a silent split-brain).
    // Fail closed BEFORE touching either resource: flock(LOCK_EX|LOCK_NB) on
    // <wal-dir>/<shard>/engine.lock. The kernel releases the lock on process
    // death, so a crashed leader's lock is never sticky; flock (not an
    // O_EXCL pidfile) is the authority — the pid payload is diagnostic only.
    const auto shard_dir = std::filesystem::path(wal_dir) / std::to_string(shard);
    {
        std::error_code mk_ec;
        std::filesystem::create_directories(shard_dir, mk_ec);
    }
    const std::string lock_path = (shard_dir / "engine.lock").string();
    const int lock_fd =
        ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd < 0 ||
        ::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        std::fprintf(stderr,
                     "FATAL: shard lock unavailable path=%s errno=%d — "
                     "another engine owns this shard WAL dir; refusing to "
                     "start (fail-closed single-writer guard)\n",
                     lock_path.c_str(), errno);
        return 1;
    }
    // Record the owner for operators (pid + ipc base). Not the guard itself —
    // the held flock is; this file's contents may be stale-read only.
    {
        if (::ftruncate(lock_fd, 0) == 0) {
            char owner[160];
            const int n =
                std::snprintf(owner, sizeof(owner),
                              "pid=%d ipc_base=%s shard=%u\n",
                              static_cast<int>(::getpid()), ipc_base.c_str(),
                              shard);
            if (n > 0 &&
                ::write(lock_fd, owner, static_cast<std::size_t>(n)) < 0) {
                // Diagnostic write only — the held flock is the guard.
            }
        }
    }
    // lock_fd intentionally stays open for the process lifetime — the kernel
    // drops the flock on exit/crash.

    // --- Transport: shm channel pair (Core endpoint) ------------------------
    // open() is authoritative; a transport that cannot attach fails closed.
    // Phase-08 Task 8.3.3 — 2048B slots: a spec-§10.2 top-20/side
    // BookSnapshot serializes to ~1.3-1.5KB, so the 1024B default could
    // never carry a conforming L2 frame (every deep-book publish dropped
    // at send). The geometry applies to both rings; the extra stride on
    // _in is harmless (orders are ~100B) and attaching Go endpoints adopt
    // the size from the ring header.
    exch::SharedMemChannel core_chan(ipc_base, static_cast<uint16_t>(shard),
                                     exch::SharedMemChannel::Endpoint::Core,
                                     /*create=*/true,
                                     exch::ShmRing::kDefaultCapacity,
                                     /*slot_payload=*/2048);
    if (!core_chan.open()) {
        std::fprintf(stderr, "FATAL: ipc channel open failed (base=%s shard=%" PRIu32 ")\n",
                     ipc_base.c_str(), shard);
        return 1;
    }

    // --- WAL: wal/{shard}/{seq_base}.wal (spec §3.4 layout) -------------------
    // Fail-closed: no journal, no engine (zero-loss invariant, spec §2.7).
    // Resume at the NEWEST segment — rotation renames to {tail_seq}.wal, so
    // always reopening 0.wal would rewind next_seq into an already-journaled
    // range and trip the next boot's SeqGap check.
    std::error_code ec;
    // shard_dir was created + locked above (single-writer guard).
    uint64_t resume_base = 0;
    bool have_segment = false;
    for (const auto& de : std::filesystem::directory_iterator(shard_dir, ec)) {
        if (!de.is_regular_file() || de.path().extension() != ".wal") continue;
        const std::string stem = de.path().stem().string();
        char* end = nullptr;
        const unsigned long long base = std::strtoull(stem.c_str(), &end, 10);
        if (end == stem.c_str() || *end != '\0') continue;
        if (!have_segment || base > resume_base) {
            resume_base = base;
            have_segment = true;
        }
    }
    const std::string wal_path =
        (shard_dir / (std::to_string(resume_base) + ".wal")).string();
    exch::WalOptions wal_opt;
    wal_opt.direct_io = wal_direct;
    exch::Wal wal(wal_path, static_cast<uint16_t>(shard), wal_opt);
    if (wal.open() != exch::WalStatus::Ok) {
        std::fprintf(stderr, "FATAL: wal open failed path=%s errno=%d\n", wal_path.c_str(),
                     wal.last_errno());
        core_chan.close();
        return 1;
    }

    // --- Pre-allocated state: no heap traffic past this point (spec §3.6) ----
    exch::MemoryPool<exch::Order> orders(exch::kOrderPoolCapacity);
    exch::OrderBook book(orders);
    // The shard's served instrument binds the book before any ingress —
    // recovery routes journaled rows through instrument_id, so the binding
    // must precede recover() or every row reads as foreign.
    exch::Instrument served{};
    served.instrument_id = instrument_id;
    served.pip_factor = 10;
    served.pip_size_ticks = 10'000;
    served.tick_size_ticks = 1'000;
    served.lot_size_units = 1;
    served.settlement_cycle = 1;  // T+1 major
    if (!symbol.empty()) {
        std::snprintf(served.symbol, sizeof(served.symbol), "%s",
                      symbol.c_str());
    }
    book.set_instrument(served);

    // ==== ENGINE WIRING (Tasks 2.3.2/2.3.3/2.3.4) ====
    // Sinks outlive the engine (declaration order = reverse destruction).
    exch::WalWriter wal_writer(&wal);            // ORDER_*/TRADE journal
    exch::IpcPublisher publisher(&core_chan);    // fills/book fan-out
    // Phase-17 Task 17.3.1 (spec §11): L3 order-level stream on the same
    // outbound channel — the engine stamps every emitted event with the
    // exact WAL seq via journal_seq(), so L3 <-> journal correlation is
    // 1:1 verifiable (§24 #318 engine half).
    exch::L3Publisher l3_pub(&core_chan);
    // Outbound is journal-first; publisher drops are channel backpressure —
    // EnginePump::note_outbound_drop accounting is wired when the pump owns
    // the outbound path (Phase-03 bridge consumes the same channel).
    exch::MatchingEngine engine(shard, book, orders, &wal_writer, &publisher,
                                &l3_pub);

    // In-process pre-trade risk (Task 2.3.3): 14 checks, <10µs, codes surface
    // verbatim as engine last_reject(). now_ns_source reads the engine's
    // TIME_TICK clock — determinism preserved end to end.
    // Explicit dev/soak opt-in: bound provider reports ACTIVE for every
    // account, and the per-account order-rate collar is lifted — soak
    // ingress (50k/s) would otherwise trip the 50/s default. The flag is
    // non-default precisely so production boots keep §2.7 fail-closed.
    exch::RiskConfig risk_cfg{};
    if (dev_all_accounts) {
        risk_cfg.order_rate_per_sec = 10'000'000;
        risk_cfg.order_rate_burst = 10'000'000;
    }
    exch::PreTradeChecker risk{risk_cfg};
    DevAccountState dev_accounts;
    if (dev_all_accounts) {
        risk.bind_accounts(&dev_accounts);
        std::fprintf(stderr, "WARN: -dev-all-accounts active — account "
                             "checks permissive (soak/dev only)\n");
    }

    // --- Production account/position state (Phase-3 Task 3.3.1) ---------
    // With -redis (and no dev override) the engine binds the
    // AccountStateCache: a control thread polls the Go-projected
    // `account:state` hash into an immutable snapshot the matching thread
    // reads per order — checks 1/3/4/8/10/13/14 then enforce real account
    // status, balances, positions, KYC and STP defaults in-process.
    // Bound-but-unverifiable fails closed (ACCOUNT_INACTIVE); dev flag
    // wins the binding when both are given. The snapshot is self-
    // describing (i:{id} -> BASE/QUOTE rows), so no symbol flag is needed
    // for balance-currency resolution.
    exch::AccountStateCache acct_state;
    exch::BilateralCreditMatrix credit_matrix;  // spec §3.3b shm screen
    std::unique_ptr<exch::RespClient> acct_redis;
    std::unique_ptr<exch::AccountStateRefresher> acct_refresh;
    std::atomic<bool> acct_stop{false};
    std::thread acct_thread;
    if (!redis_addr.empty() && !dev_all_accounts) {
        exch::RespClientConfig acfg{};
        const std::size_t colon = redis_addr.rfind(':');
        acfg.host = redis_addr.substr(0, colon);
        acfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        acct_redis = std::make_unique<exch::RespClient>(acfg);
        acct_refresh =
            std::make_unique<exch::AccountStateRefresher>(acct_redis.get());
        risk.bind_accounts(&acct_state);
        risk.bind_positions(&acct_state);
        // Synchronous first poll before the ingress ring opens — bound-
        // but-never-verified fails closed (ACCOUNT_INACTIVE) until the
        // poll thread lands a clean read.
        if (!acct_redis->connect() ||
            !acct_refresh->refresh(&acct_state)) {
            std::fprintf(stderr,
                         "WARN: account:state poll unreachable at boot — "
                         "checks 1/3/4/8/10/13/14 fail closed until the "
                         "poll thread lands a clean read\n");
        }
        exch::AccountStateRefresher* ar = acct_refresh.get();
        exch::AccountStateCache* ac = &acct_state;
        std::atomic<bool>* astop = &acct_stop;
        const auto acadence = std::chrono::milliseconds(accounts_poll_ms);
        acct_thread = std::thread([ar, ac, astop, acadence]() {
            while (!astop->load(std::memory_order_acquire)) {
                (void)ar->refresh(ac);
                std::this_thread::sleep_for(acadence);
            }
        });

        // Bilateral credit screen (spec §3.3b / §24 #403): attach the shm
        // matrix the Go BilateralCreditService publishes
        // (EXC_CREDIT_MATRIX_SHM, default exchange_credit_matrix), then
        // bind it with the snapshot's c:{account} party map into BOTH the
        // admission pre-screen and the match-time consume_or_skip gate.
        // Attach failure leaves the gate inert — every account then maps
        // to no party, so all flow is unscreened (the documented
        // "screen engages only when bound" contract).
        const char* cm_env = std::getenv("EXC_CREDIT_MATRIX_SHM");
        const std::string_view cm_name =
            (cm_env != nullptr && cm_env[0] != '\0')
                ? std::string_view(cm_env)
                : exch::BilateralCreditMatrix::kDefaultShmName;
        if (credit_matrix.open(cm_name, /*create=*/false)) {
            risk.bind_credit(&credit_matrix, &acct_state);
            engine.bind_credit(&credit_matrix, &acct_state);
            std::fprintf(stderr,
                         "bilateral credit screen bound (shm %.*s)\n",
                         static_cast<int>(cm_name.size()), cm_name.data());
        } else {
            std::fprintf(stderr,
                         "WARN: credit matrix shm %.*s unreachable — "
                         "bilateral screen inert\n",
                         static_cast<int>(cm_name.size()), cm_name.data());
        }
    }
    exch::EngineRiskBinding risk_binding{&risk, book.instrument(),
                                         engine.now_ns_ptr()};
    engine.set_risk_hook(&exch::engine_risk_check, &risk_binding);

    // --- Phase-22 Task 22.3.12 curve shard ----------------------------------
    // `-curve` co-locates N instrument books on this shard's single
    // matching thread so the shared ImpliedMatcher synthesizes liquidity
    // across the curve. Every slot shares the shard's Order pool, WAL
    // writer, outbound publisher and trade-id stream — implied fills
    // journal into sibling books under instrument_id, and one counter
    // keeps trade ids unique across the shared journal (recovery routes
    // WAL rows by instrument_id into each binding).
    exch::ImpliedMatcher implied_matcher;
    exch::CurveIngress curve_ingress(&orders);
    uint64_t curve_tid_stream = 1;
    std::deque<std::unique_ptr<CurveSlot>> curve_slots;
    const bool curve_mode = !curve_ids.empty();
    if (curve_mode) {
        if (curve_ids.size() < 2 ||
            curve_ids.size() > exch::CurveIngress::kMaxEngines) {
            std::fprintf(stderr,
                         "FATAL: -curve needs 2..%u instrument ids\n",
                         exch::CurveIngress::kMaxEngines);
            wal.close();
            core_chan.close();
            return 1;
        }
        if (curve_ids[0] != instrument_id) {
            std::fprintf(stderr,
                         "FATAL: -curve[0] (%u) must equal -instrument-id "
                         "(%u) — the primary slot owns the boot objects\n",
                         curve_ids[0], instrument_id);
            wal.close();
            core_chan.close();
            return 1;
        }
        if (!curve_symbols.empty() &&
            curve_symbols.size() != curve_ids.size()) {
            std::fprintf(stderr,
                         "FATAL: -curve-symbols count (%zu) != -curve "
                         "count (%zu)\n",
                         curve_symbols.size(), curve_ids.size());
            wal.close();
            core_chan.close();
            return 1;
        }
        engine.bind_implied(&implied_matcher);
        engine.bind_trade_id_stream(&curve_tid_stream);
        if (!curve_ingress.add_engine(&engine, served.instrument_id)) {
            std::fprintf(stderr, "FATAL: curve ingress rejected primary "
                                 "instrument %u\n", instrument_id);
            wal.close();
            core_chan.close();
            return 1;
        }
        for (std::size_t ci = 1; ci < curve_ids.size(); ++ci) {
            auto slot = std::make_unique<CurveSlot>();
            slot->ins = served;
            slot->ins.instrument_id = curve_ids[ci];
            if (!curve_symbols.empty()) {
                slot->symbol = curve_symbols[ci];
                std::snprintf(slot->ins.symbol, sizeof(slot->ins.symbol),
                              "%s", slot->symbol.c_str());
            }
            slot->book = std::make_unique<exch::OrderBook>(orders);
            slot->book->set_instrument(slot->ins);
            slot->engine = std::make_unique<exch::MatchingEngine>(
                shard, *slot->book, orders, &wal_writer, &publisher,
                &l3_pub);
            slot->risk_binding = exch::EngineRiskBinding{
                &risk, slot->book->instrument(),
                slot->engine->now_ns_ptr()};
            slot->engine->set_risk_hook(&exch::engine_risk_check,
                                        &slot->risk_binding);
            slot->engine->bind_implied(&implied_matcher);
            slot->engine->bind_trade_id_stream(&curve_tid_stream);
            if (!curve_ingress.add_engine(slot->engine.get(),
                                          curve_ids[ci])) {
                std::fprintf(stderr, "FATAL: curve ingress rejected "
                                     "instrument %u\n", curve_ids[ci]);
                wal.close();
                core_chan.close();
                return 1;
            }
            curve_slots.push_back(std::move(slot));
        }
        // Implied link table — each spec is
        // out:sign0:id0:ratio0:sign1:id1:ratio1 (signs ±1, ratios > 0).
        // Registration fails closed on any unregistered instrument.
        uint64_t link_seq = 1;
        for (const std::string& spec : implied_link_specs) {
            exch::ImpliedLink l{};
            l.link_id = link_seq++;
            int64_t v[7];
            const std::vector<std::string> toks =
                [&] { std::string t = spec;
                      for (char& ch : t) if (ch == ':') ch = ',';
                      return split_csv(t.c_str()); }();
            bool ok = toks.size() == 7;
            for (std::size_t k = 0; ok && k < 7; ++k) {
                ok = parse_i64(toks[k].c_str(), &v[k]);
            }
            if (ok) {
                l.out_instrument = static_cast<uint32_t>(v[0]);
                l.legs[0] = exch::ImpliedLeg{
                    static_cast<uint32_t>(v[2]),
                    static_cast<int8_t>(v[1]),
                    static_cast<uint32_t>(v[3])};
                l.legs[1] = exch::ImpliedLeg{
                    static_cast<uint32_t>(v[5]),
                    static_cast<int8_t>(v[4]),
                    static_cast<uint32_t>(v[6])};
                ok = implied_matcher.register_link(l);
            }
            if (!ok) {
                std::fprintf(stderr,
                             "FATAL: -implied-link '%s' invalid or "
                             "unregistered instrument\n", spec.c_str());
                wal.close();
                core_chan.close();
                return 1;
            }
        }
    }

    // --- Kill-switch suspension lattice (Task 11.3.4 step 4; 11.3.8/12) --
    // `-redis host:port` binds check 0: a control thread polls `halt:*`
    // every -halt-poll-ms (default 50ms) into an immutable snapshot the
    // matching thread reads per order. Bound-but-unverifiable rejects
    // TRADING_HALTED (fail closed); an unwired seam leaves enforcement
    // to the Go admission layer.
    exch::SuspensionFlags susp_flags;
    std::unique_ptr<exch::RespClient> susp_redis;
    std::unique_ptr<exch::SuspensionRefresher> susp_refresh;
    std::atomic<bool> susp_stop{false};
    std::thread susp_thread;
    if (!redis_addr.empty()) {
        exch::RespClientConfig rcfg{};
        const std::size_t colon = redis_addr.rfind(':');
        if (colon == std::string::npos || colon == 0) {
            std::fprintf(stderr,
                         "FATAL: -redis expects host:port (got %s)\n",
                         redis_addr.c_str());
            wal.close();
            core_chan.close();
            return 1;
        }
        rcfg.host = redis_addr.substr(0, colon);
        rcfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        susp_redis = std::make_unique<exch::RespClient>(rcfg);
        susp_refresh =
            std::make_unique<exch::SuspensionRefresher>(susp_redis.get());
        risk.bind_suspensions(&susp_flags);
        // Synchronous first poll before the ingress ring opens — orders
        // admitted after "ready" see a verified flag state, not the
        // fail-closed startup default, when Redis is reachable.
        if (!susp_redis->connect() || !susp_refresh->refresh(&susp_flags)) {
            std::fprintf(stderr,
                         "WARN: halt:* flag poll unreachable at boot — "
                         "check 0 fails closed (TRADING_HALTED) until the "
                         "poll thread lands a clean read\n");
        }
        exch::SuspensionRefresher* refresher = susp_refresh.get();
        exch::SuspensionFlags* flags = &susp_flags;
        std::atomic<bool>* stop = &susp_stop;
        const auto cadence = std::chrono::milliseconds(halt_poll_ms);
        susp_thread = std::thread([refresher, flags, stop, cadence]() {
            while (!stop->load(std::memory_order_acquire)) {
                refresher->refresh(flags);
                std::this_thread::sleep_for(cadence);
            }
        });
    }

    // --- Sanctions account flags (Phase-21 Task 21.3.10) ---------------
    // With -redis the engine binds check 0c: a dedicated RespClient +
    // control thread polls `exc:sanctions:*` at 1s cadence into the
    // SanctionsCache snapshot the matching thread reads per order.
    // Bound-but-unverifiable rejects SANCTIONS_SERVICE_UNAVAILABLE;
    // flagged accounts reject SANCTIONS_HIT. A second client is opened
    // (RespClient owns one socket — control threads never share it).
    exch::SanctionsCache sanctions_cache;
    std::unique_ptr<exch::RespClient> sanc_redis;
    std::unique_ptr<exch::SanctionsRefresher> sanc_refresh;
    std::atomic<bool> sanc_stop{false};
    std::thread sanc_thread;
    if (!redis_addr.empty()) {
        exch::RespClientConfig rcfg{};
        const std::size_t colon = redis_addr.rfind(':');
        rcfg.host = redis_addr.substr(0, colon);
        rcfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        sanc_redis = std::make_unique<exch::RespClient>(rcfg);
        sanc_refresh =
            std::make_unique<exch::SanctionsRefresher>(sanc_redis.get());
        risk.bind_sanctions(&sanctions_cache);
        if (!sanc_redis->connect() ||
            !sanc_refresh->refresh(&sanctions_cache)) {
            std::fprintf(stderr,
                         "WARN: exc:sanctions:* poll unreachable at boot — "
                         "check 0c fails closed (SANCTIONS_SERVICE_"
                         "UNAVAILABLE) until the poll thread lands a "
                         "clean read\n");
        }
        exch::SanctionsRefresher* refresher = sanc_refresh.get();
        exch::SanctionsCache* cache = &sanctions_cache;
        std::atomic<bool>* stop = &sanc_stop;
        sanc_thread = std::thread([refresher, cache, stop]() {
            while (!stop->load(std::memory_order_acquire)) {
                refresher->refresh(cache);
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        });
    }

    // --- Phase-15 instrument feed (Tasks 15.3.3/15.3.4/15.3.6/15.3.10) ----
    // With -redis + -symbol the engine binds a dedicated control poll of
    // instrument:status/auction:{symbol} + market:hours. The matching
    // thread reads the immutable snapshot only — every Redis round trip is
    // on this thread; a dead/unparseable poll marks the feed unverifiable
    // and admission fails closed until a clean poll lands.
    exch::InstrumentFeed instr_feed;
    std::unique_ptr<exch::RespClient> feed_redis;
    std::unique_ptr<exch::InstrumentFeedRefresher> feed_refresh;
    std::atomic<bool> feed_stop{false};
    std::thread feed_thread;
    if (!redis_addr.empty() && !symbol.empty()) {
        exch::RespClientConfig fcfg{};
        const std::size_t colon = redis_addr.rfind(':');
        fcfg.host = redis_addr.substr(0, colon);
        fcfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        feed_redis = std::make_unique<exch::RespClient>(fcfg);
        feed_refresh =
            std::make_unique<exch::InstrumentFeedRefresher>(
                feed_redis.get(), symbol);
        engine.bind_instrument_feed(&instr_feed);
        // Synchronous first poll — bound-but-never-verified fails closed;
        // one clean poll up front makes the boot's verdict useful.
        if (!feed_redis->connect() ||
            !feed_refresh->refresh(&instr_feed)) {
            std::fprintf(stderr,
                         "WARN: instrument feed poll unreachable at boot — "
                         "lifecycle/hours gates fail closed until the poll "
                         "thread lands a clean read\n");
        }
        exch::InstrumentFeedRefresher* fr = feed_refresh.get();
        exch::InstrumentFeed* feed = &instr_feed;
        std::atomic<bool>* fstop = &feed_stop;
        const auto cadence = std::chrono::milliseconds(feed_poll_ms);
        feed_thread = std::thread([fr, feed, fstop, cadence]() {
            while (!fstop->load(std::memory_order_acquire)) {
                (void)fr->refresh(feed);
                std::this_thread::sleep_for(cadence);
            }
        });
    } else if (!symbol.empty()) {
        std::fprintf(stderr,
                     "WARN: -symbol given without -redis — instrument feed "
                     "unbound (lifecycle/hours enforced by the Go gates)\n");
    }

    // Curve-slot instrument feeds (Task 22.3.12): identical bind per
    // slot symbol — unbound slots keep the same fail-closed seam as a
    // symbol-less single book.
    for (auto& sp : curve_slots) {
        if (sp->symbol.empty() || redis_addr.empty()) continue;
        exch::RespClientConfig fcfg{};
        const std::size_t colon = redis_addr.rfind(':');
        fcfg.host = redis_addr.substr(0, colon);
        fcfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        sp->feed_redis = std::make_unique<exch::RespClient>(fcfg);
        sp->feed_refresh =
            std::make_unique<exch::InstrumentFeedRefresher>(
                sp->feed_redis.get(), sp->symbol);
        sp->engine->bind_instrument_feed(&sp->instr_feed);
        if (!sp->feed_redis->connect() ||
            !sp->feed_refresh->refresh(&sp->instr_feed)) {
            std::fprintf(stderr,
                         "WARN: instrument feed poll unreachable at boot "
                         "for %s — lifecycle/hours gates fail closed until "
                         "the poll thread lands a clean read\n",
                         sp->symbol.c_str());
        }
        sp->feed_stop = std::make_unique<std::atomic<bool>>(false);
        exch::InstrumentFeedRefresher* fr = sp->feed_refresh.get();
        exch::InstrumentFeed* feed = &sp->instr_feed;
        std::atomic<bool>* fstop = sp->feed_stop.get();
        const auto cadence = std::chrono::milliseconds(feed_poll_ms);
        sp->feed_thread = std::thread([fr, feed, fstop, cadence]() {
            while (!fstop->load(std::memory_order_acquire)) {
                (void)fr->refresh(feed);
                std::this_thread::sleep_for(cadence);
            }
        });
    }

    // --- Phase-16 mark/index oracle feed (Tasks 16.3.17/16.3.22) ----------
    // With -redis + -symbol the engine binds a dedicated control poll of
    // oracle:mark|index:{symbol}[:ts]. MARK_PRICE/INDEX_PRICE conditional
    // triggers evaluate only against this snapshot plus the 5s staleness
    // gate (MatchingEngine::kOracleStaleNs); unbound or unverifiable means
    // those sources freeze fail-closed while LAST_PRICE stays live.
    exch::PriceOracleFeed oracle_feed;
    std::unique_ptr<exch::RespClient> oracle_redis;
    std::unique_ptr<exch::PriceOracleFeedRefresher> oracle_refresh;
    std::atomic<bool> oracle_stop{false};
    std::thread oracle_thread;
    if (!redis_addr.empty() && !symbol.empty()) {
        exch::RespClientConfig ocfg{};
        const std::size_t colon = redis_addr.rfind(':');
        ocfg.host = redis_addr.substr(0, colon);
        ocfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        oracle_redis = std::make_unique<exch::RespClient>(ocfg);
        std::string oracle_sym;
        oracle_refresh =
            std::make_unique<exch::PriceOracleFeedRefresher>(
                oracle_redis.get(), symbol, &oracle_sym);
        engine.bind_oracle_feed(&oracle_feed);
        if (!oracle_redis->connect() ||
            !oracle_refresh->refresh(&oracle_feed)) {
            std::fprintf(stderr,
                         "WARN: oracle feed poll unreachable at boot — "
                         "MARK/INDEX conditional sources freeze until the "
                         "poll thread lands a clean read\n");
        }
        exch::PriceOracleFeedRefresher* orf = oracle_refresh.get();
        exch::PriceOracleFeed* ofeed = &oracle_feed;
        std::atomic<bool>* ostop = &oracle_stop;
        const auto ocadence = std::chrono::milliseconds(feed_poll_ms);
        oracle_thread = std::thread([orf, ofeed, ostop, ocadence]() {
            while (!ostop->load(std::memory_order_acquire)) {
                (void)orf->refresh(ofeed);
                std::this_thread::sleep_for(ocadence);
            }
        });
    }

    // Curve-slot oracle feeds (Task 22.3.12) — same per-symbol binding.
    for (auto& sp : curve_slots) {
        if (sp->symbol.empty() || redis_addr.empty()) continue;
        exch::RespClientConfig ocfg{};
        const std::size_t colon = redis_addr.rfind(':');
        ocfg.host = redis_addr.substr(0, colon);
        ocfg.port = static_cast<uint16_t>(
            std::strtoul(redis_addr.c_str() + colon + 1, nullptr, 10));
        sp->oracle_redis = std::make_unique<exch::RespClient>(ocfg);
        sp->oracle_refresh =
            std::make_unique<exch::PriceOracleFeedRefresher>(
                sp->oracle_redis.get(), sp->symbol, nullptr);
        sp->engine->bind_oracle_feed(&sp->oracle_feed);
        if (!sp->oracle_redis->connect() ||
            !sp->oracle_refresh->refresh(&sp->oracle_feed)) {
            std::fprintf(stderr,
                         "WARN: oracle feed poll unreachable at boot for "
                         "%s — MARK/INDEX conditional sources freeze until "
                         "the poll thread lands a clean read\n",
                         sp->symbol.c_str());
        }
        sp->oracle_stop = std::make_unique<std::atomic<bool>>(false);
        exch::PriceOracleFeedRefresher* orf = sp->oracle_refresh.get();
        exch::PriceOracleFeed* ofeed = &sp->oracle_feed;
        std::atomic<bool>* ostop = sp->oracle_stop.get();
        const auto ocadence = std::chrono::milliseconds(feed_poll_ms);
        sp->oracle_thread = std::thread([orf, ofeed, ostop, ocadence]() {
            while (!ostop->load(std::memory_order_acquire)) {
                (void)orf->refresh(ofeed);
                std::this_thread::sleep_for(ocadence);
            }
        });
    }

    // --- Snapshot sink + cadence (Task 2.3.4; Phase-02.5 finding) -----------
    // Without periodic snapshots recovery replays the WHOLE journal —
    // measured 65s at 3h/21GB on the soak bench, over the <10s AC. The
    // FileSnapshotSink is the Phase-02 durable home (PostgreSQL
    // book_snapshots sink is Phase-04 scope, same interface).
    const auto snap_root =
        std::filesystem::path(snap_dir) / std::to_string(shard);
    exch::FileSnapshotSink snap_sink(snap_root.string(),
                                     static_cast<uint16_t>(shard));
    exch::SnapshotPolicy snap_policy{};
    if (snapshot_trades != 0) snap_policy.trade_interval = snapshot_trades;
    if (snapshot_interval_s != 0) {
        snap_policy.interval_ns =
            static_cast<uint64_t>(snapshot_interval_s) * 1'000'000'000ull;
    }
    exch::SnapshotStore snap_store(snap_sink, snap_policy);

    // Task 4.3.1 — PostgreSQL snapshot persistence seam. The snap files
    // remain the bulk transport (shared dir); the ring pair carries only
    // the compact ready/ack descriptors:
    //   "{base}_{shard}_snap"      core -> Go   SnapReadyMsg
    //   "{base}_{shard}_snap_ack"  Go -> core   SnapAckMsg (trim gate)
    exch::SnapshotManager snap_mgr(static_cast<uint16_t>(shard), snap_sink);
    snap_mgr.open(exch::snap_ready_name(ipc_base,
                                        static_cast<uint16_t>(shard)),
                  exch::snap_ack_name(ipc_base, static_cast<uint16_t>(shard)));
    if (!snap_mgr.notify_open() || !snap_mgr.ack_open()) {
        std::fprintf(stderr,
                     "WARN: snapshot PG seam degraded (notify=%d ack=%d) — "
                     "Go recovery dir-scan still persists snapshots; "
                     "WAL trim idles until ack ring attaches\n",
                     snap_mgr.notify_open() ? 1 : 0,
                     snap_mgr.ack_open() ? 1 : 0);
    }
    SnapshotCtx snap_ctx{&snap_store, &book, &wal, &snap_mgr, instrument_id, 0,
                         false, false, &engine.tid_stream(), &engine};
    engine.set_snapshot_hook(&on_snapshot_tick, &snap_ctx);
    // Curve slots share the shard's store/mgr — each book snapshots under
    // its own instrument_id (Task 22.3.12).
    for (std::size_t ci = 0; ci < curve_slots.size(); ++ci) {
        CurveSlot* sp = curve_slots[ci].get();
        sp->snap_ctx = SnapshotCtx{&snap_store, sp->book.get(), &wal,
                                   &snap_mgr, curve_ids[ci + 1], 0, false,
                                   false, &sp->engine->tid_stream(),
                                   sp->engine.get()};
        sp->engine->set_snapshot_hook(&on_snapshot_tick, &sp->snap_ctx);
    }

    // --- Boot recovery (Task 2.3.4 / Phase-02.5 failover benchmark) --------
    // Replay snapshot + WAL tail into the book BEFORE the pump opens the
    // ingress ring: a restarted shard resumes with the exact pre-crash state.
    // Fail-closed — an unverifiable journal halts the boot (spec §2.7/§3.5).
    // Task 4.3.5 graduated ladder: Level-1 torn-tail CRC repair + replay →
    // Level-2 snapshot rebase → Level-3 fail-closed halt (recovery_reports
    // JSONL row + ALERT_P1, MarketDataOnly pinned).
    exch::ModeManager modes;
    if (follower) {
        // Warm-standby follower (Task 4.3.5): never treats its local WAL as
        // authoritative — no snapshot load, no replay; book starts empty
        // and leader output feeds it via the Phase-06 transport seam.
        std::fprintf(stderr,
                     "exchange_engine: follower mode — snapshot load and WAL "
                     "replay skipped; book is empty until the leader-output "
                     "seam binds (no trading traffic before promotion)\n");
    } else {
        exch::RecoveryManager recovery(shard, snap_sink);
        // Curve mode: every slot's (instrument, book, shared pool) triple
        // binds — journaled rows route by instrument_id into each book.
        std::vector<exch::RecoveryBookBinding> curve_bindings{
            {instrument_id, &book, &orders}};
        for (auto& sp : curve_slots) {
            curve_bindings.push_back(
                {static_cast<uint32_t>(sp->ins.instrument_id),
                 sp->book.get(), &orders});
        }
        const exch::RecoveryLadderResult lad = recovery.recover_ladder(
            shard_dir.string(), std::span<const exch::RecoveryBookBinding>(
                curve_bindings.data(), curve_bindings.size()),
            report_log);
        const exch::RecoveryResult& rr = lad.result;
        if (lad.outcome == exch::RecoveryOutcome::HALTED) {
            // Level 3 — the ladder already appended the WAL_RECOVERY_HALT
            // row and emitted ALERT_P1. Pin MarketDataOnly and stop before
            // any traffic can reach the book (fail-closed, spec §2.7).
            modes.set_mode(exch::DegradationMode::MarketDataOnly,
                           "wal recovery halt — unrecoverable divergence");
            std::fprintf(stderr,
                         "FATAL: WAL_RECOVERY_HALT status=%d "
                         "first_divergent_seq=%llu instrument=%u "
                         "detail=%s runbook=docs/runbooks/wal-recovery-halt.md\n",
                         static_cast<int>(rr.status),
                         (unsigned long long)rr.first_divergent_seq,
                         rr.detail_instrument, rr.detail);
            wal.close();
            core_chan.close();
            return 1;
        }
        if (lad.outcome != exch::RecoveryOutcome::CLEAN) {
            // Repaired or rebased — Maintenance-resume probe gate (spec §3.5
            // step a): prove the recovered engine executes a full order
            // lifecycle on a synthetic order before traffic may reopen.
            modes.set_mode(exch::DegradationMode::Maintenance,
                           "recovery repair — synthetic probe gate");
            const uint64_t base_orders = book.live_orders();
            const char* violation = nullptr;
            bool probe_ok = book.validate(&violation);
            if (probe_ok) {
                exch::Order* p = orders.alloc();
                if (p != nullptr) {
                    *p = exch::Order{};
                    p->id = 0xFFFFFFFFFFFFFE00ULL;  // probe sentinel id
                    p->account_id = 1;
                    p->side = exch::Side::BUY;
                    p->type = exch::OrderType::LIMIT;
                    p->tif = exch::TimeInForce::GTC;
                    p->price_ticks = 1;  // far off any real touch
                    p->qty_units = 1;
                    p->timestamp_ns = exch::now_ns();
                    exch::OrderAux aux{};
                    engine.on_order_received(p, aux);
                    engine.on_cancel_received(p->id, p->account_id);
                    const char* v2 = nullptr;
                    probe_ok = book.validate(&v2) &&
                               book.live_orders() == base_orders;
                    if (!probe_ok && v2 != nullptr) violation = v2;
                } else {
                    probe_ok = false;
                }
            }
            if (!probe_ok) {
                modes.set_mode(exch::DegradationMode::MarketDataOnly,
                               "recovery probe failed");
                std::fprintf(stderr,
                             "ALERT_P1 WAL_RECOVERY_HALT shard=%" PRIu32
                             " detail=\"post-repair probe failed: %s\" "
                             "runbook=docs/runbooks/wal-recovery-halt.md\n",
                             shard,
                             violation != nullptr ? violation
                                                  : "probe alloc/exhausted");
                wal.close();
                core_chan.close();
                return 1;
            }
            modes.set_mode(exch::DegradationMode::Normal,
                           "recovery probe passed — traffic reopened");
        }
        // Per-boot counters must never restart below ids the journal
        // already issued. The replay window alone does not prove them:
        // snapshot-covered spans and aux-only boots carry no TRADE rows,
        // and a wiped journal generation carries nothing at all — in
        // every such case the dedup ledger would silently drop re-issued
        // trade_ids (spec §2.7). The recovered journal tail is the floor
        // any WAL-retaining restart can prove: every journaled fill
        // consumed a seq below it, so ids/seqs resuming at the tail can
        // never collide with committed ledger or JetStream dedup keys.
        if (rr.wal_tail > 0) {
            engine.seed_trade_id(rr.wal_tail);
            engine.seed_emit_seq(rr.wal_tail);
            publisher.seed_pub_seq(rr.wal_tail);
            for (auto& sp : curve_slots) {
                sp->engine->seed_emit_seq(rr.wal_tail);
            }
        }
        if (rr.max_trade_id > 0) {
            // Post-recovery fills must not reuse journaled trade ids — the
            // dedup ledger would silently drop them on the next restart.
            engine.seed_trade_id(rr.max_trade_id + 1);
        }
        // Phase-15 — adopt the replayed auction/lifecycle position into the
        // live engine BEFORE the ingress ring opens: an armed CALL resumes
        // accumulating toward its journaled deadline, a journaled
        // quarantine keeps the book halted, and the consumed-auction
        // dedupe ledger blocks re-entry into a completed CALL. Parked
        // nodes live in `orders` (the binding pool — shared with the live
        // engine), so adoption moves ownership, not memory.
        if (const auto* ra =
                recovery.recovered_auction_state(instrument_id)) {
            engine.adopt_auction_state(ra->phase, ra->auction_id,
                                       ra->deadline_ns, ra->extensions,
                                       ra->awaiting, ra->last_completed,
                                       ra->quarantined, ra->quarantine_code,
                                       ra->parked_head, ra->parked_count);
            if (ra->phase != exch::MatchingEngine::kAuctionPhaseNone ||
                ra->quarantined) {
                std::fprintf(stderr,
                             "recovery: auction state adopted — phase=%u "
                             "auction_id=%lld deadline=%lld ext=%u "
                             "quarantined=%d parked=%u\n",
                             static_cast<unsigned>(ra->phase),
                             (long long)ra->auction_id,
                             (long long)ra->deadline_ns,
                             static_cast<unsigned>(ra->extensions),
                             ra->quarantined ? 1 : 0, ra->parked_count);
            }
        }
        // v3 aux adoption (pending stops, GTD/DAY expiry re-arm, iceberg
        // reserves, OCO links, pegs) — the replay engine's drained side
        // tables move into the live engine BEFORE the ingress ring opens.
        // Pending nodes live in `orders` (the binding pool shared with the
        // live engine) — adoption moves ownership, not memory.
        if (auto* aux = recovery.recovered_aux_state(instrument_id)) {
            const std::size_t pendings = aux->pendings.size();
            const std::size_t metas = aux->metas.size();
            engine.adopt_aux_state(std::move(*aux));
            if (pendings + metas > 0) {
                std::fprintf(stderr,
                             "recovery: aux state adopted — pendings=%zu "
                             "metas=%zu\n",
                             pendings, metas);
            }
        }
        // Curve slots adopt their own replayed auction/lifecycle state.
        for (auto& sp : curve_slots) {
            const uint32_t sid =
                static_cast<uint32_t>(sp->ins.instrument_id);
            if (const auto* ra = recovery.recovered_auction_state(sid)) {
                sp->engine->adopt_auction_state(
                    ra->phase, ra->auction_id, ra->deadline_ns,
                    ra->extensions, ra->awaiting, ra->last_completed,
                    ra->quarantined, ra->quarantine_code, ra->parked_head,
                    ra->parked_count);
            }
            if (auto* aux = recovery.recovered_aux_state(sid)) {
                sp->engine->adopt_aux_state(std::move(*aux));
            }
        }
        std::fprintf(stderr,
                     "recovery: level=%u entries=%llu applied=%llu "
                     "derived=%llu dedup=%llu covered_gap_seqs=%llu "
                     "tail=%llu%s%s\n",
                     static_cast<unsigned>(lad.level),
                     (unsigned long long)rr.entries_replayed,
                     (unsigned long long)rr.mutations_applied,
                     (unsigned long long)rr.trades_derived,
                     (unsigned long long)rr.dedup_skips,
                     (unsigned long long)rr.covered_gap_seqs,
                     (unsigned long long)rr.wal_tail,
                     rr.tail_truncated ? " (torn tail truncated)" : "",
                     rr.snapshot_fallback ? " (snapshot fallback)" : "");
    }

    exch::HealthChecker health(modes);
    exch::LeaderElection election(shard);
    (void)health;
    (void)election;

    // --- Pump + loop ---------------------------------------------------------
    exch::MatchingEngineIngress single_ingress(&engine);
    exch::IEngineIngress* ingress =
        curve_mode
            ? static_cast<exch::IEngineIngress*>(&curve_ingress)
            : static_cast<exch::IEngineIngress*>(&single_ingress);
    exch::EnginePump pump(&core_chan, &core_chan, ingress, &orders, &wal);
    pump.set_report_sink(stderr_alert, nullptr);

    // --- IMP-PLAN Phase-3 Task 4: cross-shard coordinators -------------------
    // -xshard-ctl binds ONE Aeron channel pair to BOTH basket protocols via
    // CtlDemux (shared CrossShardCtlHeader magic discriminates
    // kBasketCtlMagic vs kOptCtlMagic — the documented one-stream design).
    // opt = canonical TRY_MATCH hot path (Task 2.3.25); two_pc = the
    // Task 2.3.8 reservation/bookkeeping substrate (participant role —
    // remote coordinators can still target this shard's headroom).
    // -margin-ctl binds the Task 2.3.12 cross-shard margin coordinator on
    // the margin_ctl_* URI pair the Go risk services consume.
    // Engine direction: engine SENDS on *_out / margin_ctl_in_, POLLS on
    // *_in / margin_ctl_out_ (relay-side mirroring convention).
    if (margin_instrument_id == 0) margin_instrument_id = instrument_id;
    BasketExecCtx bexec;
    TwoPcBalanceCtx two_pc_ctx_;
    std::unique_ptr<exch::AeronChannel> xctl_chan;
    std::unique_ptr<exch::CtlDemux> xctl_demux;
    std::unique_ptr<exch::CrossShardCoordinator> basket_2pc;
    std::unique_ptr<exch::OptimisticShardCoordinator> opt_coord;
    std::unique_ptr<exch::AeronChannel> mctl_chan;
    std::unique_ptr<exch::CrossShardMarginCoordinator> margin_coord;
    std::unique_ptr<XShardMarginCheck> margin_adapter;
    if (xshard_ctl) {
        exch::AeronChannelConfig xc{};
        xc.in_uri = "aeron:ipc?alias=xshard_ctl_in_" + std::to_string(shard);
        xc.out_uri = "aeron:ipc?alias=xshard_ctl_out_" + std::to_string(shard);
        xc.in_stream_id = 1202;
        xc.out_stream_id = 1201;
        xctl_chan = std::make_unique<exch::AeronChannel>(xc);
        if (!xctl_chan->open()) {
            std::fprintf(stderr,
                         "WARN: xshard ctl Aeron open failed (driver down?) "
                         "— coordinators bound channel-less; remote "
                         "participant traffic unreachable (fail closed)\n");
        }
        xctl_demux = std::make_unique<exch::CtlDemux>(xctl_chan.get());

        exch::BasketCoordinatorOptions bopts{};
        bopts.shard_id = static_cast<uint16_t>(shard);
        basket_2pc = std::make_unique<exch::CrossShardCoordinator>(
            xctl_demux->basket_channel(), &wal, bopts);

        exch::OptimisticCoordinatorOptions oopts{};
        oopts.shard_id = static_cast<uint16_t>(shard);
        opt_coord = std::make_unique<exch::OptimisticShardCoordinator>(
            xctl_demux->opt_channel(), &wal, oopts);

        bexec.ingress = ingress;
        bexec.orders = &orders;
        opt_coord->set_match_exec(&basket_match_exec, &bexec);
        opt_coord->set_unwind_exec(&basket_unwind_exec, &bexec);
        opt_coord->set_gl_sink(&basket_gl_sink, &bexec);

        // Taker-fill observation on every engine this ingress can route to
        // (curve slots match basket legs on their own books too).
        engine.set_fill_observer(&basket_fill_observe, &bexec);
        for (auto& sp : curve_slots) {
            sp->engine->set_fill_observer(&basket_fill_observe, &bexec);
        }

        // 2PC reserve unit: account balance in the QUOTE ccy of
        // -margin-instrument (USD-quoted default = settlement ccy). The
        // protocol's amount_units is caller-opaque; the Go submitter emits
        // quote-notional of the same anchor — one documented unit end to end.
        two_pc_ctx_.accounts =
            dev_all_accounts ? static_cast<exch::IAccountState*>(&dev_accounts)
                             : static_cast<exch::IAccountState*>(&acct_state);
        two_pc_ctx_.instrument_id = margin_instrument_id;
        basket_2pc->set_balance_provider(&two_pc_balance, &two_pc_ctx_);
        // 2PC leg-state notices (Reserved/Activated/Released/Restituted):
        // the engine exposes no reserved-order state to transition into —
        // order lifecycle execution rides the optimistic path — so the
        // notices are the audit trail of record (loud, one line each).
        basket_2pc->set_leg_sink(&basket_leg_audit, nullptr);

        pump.set_cross_shard(opt_coord.get(), basket_2pc.get(),
                             xctl_demux.get(), &publisher);
        std::fprintf(stderr,
                     "xshard-ctl: basket 2PC + optimistic coordinators "
                     "bound (Aeron xshard_ctl_{in,out}_%u streams 1202/1201)\n",
                     shard);
    }
    if (margin_ctl) {
        exch::AeronChannelConfig mc{};
        mc.in_uri = "aeron:ipc?alias=margin_ctl_out_" + std::to_string(shard);
        mc.out_uri = "aeron:ipc?alias=margin_ctl_in_" + std::to_string(shard);
        mc.in_stream_id = 1102;
        mc.out_stream_id = 1101;
        mctl_chan = std::make_unique<exch::AeronChannel>(mc);
        if (!mctl_chan->open()) {
            std::fprintf(stderr,
                         "WARN: margin ctl Aeron open failed — coordinator "
                         "bound channel-less; cross-shard margin fails "
                         "closed (pessimistic floor)\n");
        }
        exch::MarginCoordinatorOptions mopts{};
        mopts.shard_id = static_cast<uint16_t>(shard);
        margin_coord = std::make_unique<exch::CrossShardMarginCoordinator>(
            mctl_chan.get(), &wal, mopts);
        margin_adapter = std::make_unique<XShardMarginCheck>(
            margin_coord.get(), margin_instrument_id);
        risk.bind_margin(margin_adapter.get());
        pump.set_margin_coordinator(margin_coord.get());
        std::fprintf(stderr,
                     "margin-ctl: CrossShardMarginCoordinator bound "
                     "(margin_ctl_{in,out}_%u, soft budget 500us)\n", shard);
    }
    // Boot recovery for coordinator WAL event families (OPT_*/BASKET_* —
    // appended types from Task 4a). Each coordinator scans the journal for
    // its own payloads; recovered OPT_FILL rows re-seed the exec ctx's leg
    // table so post-restart unwinds can resolve side/instrument.
    if (!follower && (opt_coord != nullptr || basket_2pc != nullptr ||
                      margin_coord != nullptr)) {
        if (opt_coord != nullptr) {
            exch::WalReader cr(wal_path);
            if (cr.is_open()) {
                opt_coord->recover(cr);
            }
        }
        if (basket_2pc != nullptr) {
            exch::WalReader cr(wal_path);
            if (cr.is_open()) {
                basket_2pc->recover(cr);
            }
        }
        if (margin_coord != nullptr) {
            exch::WalReader cr(wal_path);
            if (cr.is_open()) {
                margin_coord->recover(cr);
            }
        }
        // Re-seed unwind leg descriptors from journaled OPT_FILL payloads —
        // a recovered in-flight op can still unwind correctly after restart.
        exch::WalReader fr(wal_path);
        if (fr.is_open()) {
            exch::WalEntryView v;
            while (fr.next(v) == exch::WalScanStep::Entry) {
                if (static_cast<uint8_t>(v.type) ==
                        exch::kWalEvtOptFill &&
                    v.payload_len == sizeof(exch::WalOptFillPayload)) {
                    exch::WalOptFillPayload p;
                    std::memcpy(&p, v.payload, sizeof(p));
                    basket_remember_leg(&bexec, p.op_hi, p.op_lo,
                                        static_cast<uint8_t>(p.leg_index),
                                        p.instrument_id, p.side,
                                        p.order_id, p.account_id);
                }
            }
        }
    }

    // Task 9.3.11 — trace_id continuity HTTP -> Aeron -> C++ -> Aeron ->
    // Go (spec §19.12 byte contract): bind both outbound publishers to the
    // pump's TraceSlot so frames emitted inside a traced dispatch echo the
    // 64B EXCTRACE block verbatim back to the Go consumers.
    publisher.set_trace_slot(pump.trace_slot());
    l3_pub.set_trace_slot(pump.trace_slot());
    // `order.match` spans: opt-in JSONL file sink (node-local scrape into
    // the otel collector, same payload shape as the Go FileExporter).
    // EXC_TRACE_FILE unset => spans counted (spans_emitted) but dropped —
    // tracing never backpressures the hot path.
    std::FILE* trace_fp = nullptr;
    if (const char* tp = std::getenv("EXC_TRACE_FILE");
        tp != nullptr && tp[0] != '\0') {
        trace_fp = std::fopen(tp, "a");
        if (trace_fp != nullptr) {
            pump.set_span_sink(exch::file_span_sink, trace_fp);
        } else {
            std::fprintf(stderr, "WARN: EXC_TRACE_FILE=%s unwritable\n", tp);
        }
    }

    std::FILE* poison_fp = std::fopen(poison_path.c_str(), "a");
    pump.set_poison_sink(file_poison_sink, poison_fp);

    exch::EngineLoopConfig lcfg;
    lcfg.idle_sleep_ns = idle_sleep_ns;
    if (tick_interval_ns > 0) lcfg.tick_interval_ns = tick_interval_ns;
    exch::EngineLoop loop(&pump, lcfg);
    loop.set_report_sink(stderr_alert, nullptr);

    ::signal(SIGTERM, on_term_sig);
    ::signal(SIGINT, on_term_sig);

    (void)loop.start_watchdog(watchdog_report, nullptr);

    std::printf("shard %" PRIu32 " ready at %" PRIu64 " ns (ipc=%s wal=%s)\n", shard,
                exch::now_ns(), ipc_base.c_str(), wal_path.c_str());
    std::fflush(stdout);  // readiness line must land even when piped

    // Task 9.3.28 — systemd Tier-1 supervision (spec §19.13.3): READY=1,
    // then pet WATCHDOG=1 every 400ms while the loop beat stays fresh
    // (WatchdogSec=1s -> 2.5x margin). A stalled loop stops being petted
    // and systemd kills the unit; NOTIFY_SOCKET absent (dev) -> inert.
    exch::SdNotify sdnotify;
    sdnotify.ready();
    std::atomic<bool> sd_pet_stop{false};
    std::jthread sd_pet([&, warn_ns = loop.watchdog().thresholds().warn_ns] {
        while (!sd_pet_stop.load(std::memory_order_acquire)) {
            const int64_t stale = static_cast<int64_t>(exch::steady_ns()) -
                                  loop.last_beat_mono_ns().load(std::memory_order_acquire);
            if (stale < warn_ns) {
                sdnotify.watchdog();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
    });

    // Inbound ready fence (spec §2.7 zero-loss pessimism): every _in slot
    // pending at this instant was enqueued while the engine was down or
    // still in WAL/snapshot recovery — long past the gateway's bounded
    // submit-ack window. Dispatching them now would journal+book orders
    // the read model terminal-rejected at timeout (observed: a timed-out
    // submit surviving in the ring and landing post-restart). Discard
    // the backlog; the gateway fails those submits closed, and slots
    // committed after the fence snapshot are served normally.
    if (const uint64_t stale = core_chan.inbound().discard_pending(); stale != 0) {
        std::fprintf(stderr,
                     "WARN: inbound ready fence dropped %llu stale frame(s) "
                     "enqueued before ready\n",
                     static_cast<unsigned long long>(stale));
    }

    loop.run(&g_stop);  // matching thread = main thread; SIGTERM exits cleanly.

    // Stop the control-path poll threads before their targets leave scope.
    susp_stop.store(true, std::memory_order_release);
    sanc_stop.store(true, std::memory_order_release);
    acct_stop.store(true, std::memory_order_release);
    feed_stop.store(true, std::memory_order_release);
    oracle_stop.store(true, std::memory_order_release);
    for (auto& sp : curve_slots) {
        if (sp->feed_stop != nullptr) {
            sp->feed_stop->store(true, std::memory_order_release);
        }
        if (sp->oracle_stop != nullptr) {
            sp->oracle_stop->store(true, std::memory_order_release);
        }
    }
    if (susp_thread.joinable()) susp_thread.join();
    if (sanc_thread.joinable()) sanc_thread.join();
    if (acct_thread.joinable()) acct_thread.join();
    if (feed_thread.joinable()) feed_thread.join();
    if (oracle_thread.joinable()) oracle_thread.join();
    for (auto& sp : curve_slots) {
        if (sp->feed_thread.joinable()) sp->feed_thread.join();
        if (sp->oracle_thread.joinable()) sp->oracle_thread.join();
    }

    sd_pet_stop.store(true, std::memory_order_release);
    sd_pet.join();
    sdnotify.stopping();
    loop.stop_watchdog();
    // Drain snapshot: a graceful stop leaves a fresh base so the next boot
    // replays only the post-snapshot tail instead of the whole journal.
    // The aux block carries the engine side tables (pending stops, expiry
    // heap, iceberg reserves, OCO links, pegs) — a failed export skips the
    // snapshot entirely rather than trimming WAL past un-captured state.
    exch::SnapshotAuxState drain_aux;
    if (engine.export_aux_state(drain_aux) &&
        snap_store.force_snapshot(book, instrument_id, wal.tail_seq(),
                                  engine.tid_stream(), &drain_aux) ==
            exch::SnapshotOutcome::Taken) {
        std::fprintf(stderr, "snapshot stored at seq=%llu\n",
                     (unsigned long long)wal.tail_seq());
        (void)snap_mgr.notify_stored(instrument_id,
                                     snap_store.last_snapshot_seq());
    }
    // Curve slots snapshot under their own instrument ids.
    for (auto& sp : curve_slots) {
        const uint32_t sid =
            static_cast<uint32_t>(sp->ins.instrument_id);
        exch::SnapshotAuxState slot_aux;
        if (sp->engine->export_aux_state(slot_aux) &&
            snap_store.force_snapshot(*sp->book, sid, wal.tail_seq(),
                                      sp->engine->tid_stream(), &slot_aux) ==
                exch::SnapshotOutcome::Taken) {
            (void)snap_mgr.notify_stored(sid,
                                         snap_store.last_snapshot_seq());
        }
    }
    // Last ack drain before the WAL closes: a confirmation that arrived
    // during the final snapshot still gets its trim.
    (void)snap_mgr.poll_acks(wal);
    snap_mgr.close();
    (void)wal.flush();
    wal.close();
    core_chan.close();
    if (poison_fp != nullptr) std::fclose(poison_fp);
    if (trace_fp != nullptr) std::fclose(trace_fp);
    std::fprintf(stderr, "shard %" PRIu32 " stopped\n", shard);
    return 0;
}
