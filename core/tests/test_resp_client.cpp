// Task 2.3.5/2.3.6 — RespClient tests.
//
// Three layers:
//   * hermetic socketpair tests — a scripted RESP peer verifies exact wire
//     encoding and feeds canned replies (no Redis needed);
//   * Redis binding tests — the same scripted peer drives the RespClient-
//     backed stores/refreshers (RedisModeStore, RedisLeaseStore,
//     SuspensionRefresher, PriceOracleFeedRefresher,
//     InstrumentFeedRefresher) so their request shapes and fail-closed
//     paths are covered without a live server;
//   * live tests gated on EXC_REDIS_TEST_ADDR (host:port of the dev
//     coordination instance, e.g. 127.0.0.1:16379) — skipped when unset.

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "degradation/ModeManager.hpp"
#include "degradation/RedisModeStore.hpp"
#include "election/LeaderLeaseStore.hpp"
#include "redis/RespClient.hpp"
#include "risk/InstrumentFeed.hpp"
#include "risk/InstrumentFeedRefresher.hpp"
#include "risk/PriceOracleFeed.hpp"
#include "risk/SuspensionFlags.hpp"
#include "risk/SuspensionRefresher.hpp"

namespace {

// --- scripted RESP peer -------------------------------------------------------
//
// Minimal server-side RESP request parser: reads `*N\r\n$len\r\narg\r\n…`
// frames off the socket and replies with the canned response for that round
// (queue order). A reply entry of "@sleep:ms" sleeps instead — used to force
// client-side timeouts. "@close" closes the connection.

struct FakePeer {
    int fd = -1;
    std::thread th;
    std::atomic<bool> stop{false};
    std::deque<std::string> replies;
    std::vector<std::vector<std::string>> requests;  // parsed args per command

    bool start(int peer_fd) {
        fd = peer_fd;
        th = std::thread([this] { serve(); });
        return true;
    }

    void serve() {
        std::string in;
        char buf[1024];
        while (!stop.load()) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n == 0) return;              // peer closed
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    // Idle: drain any complete frame that has landed (records
                    // the request even with no reply queued), else wait.
                    if (!try_drain(in)) ::usleep(1000);
                    continue;
                }
                return;
            }
            in.append(buf, static_cast<size_t>(n));
            try_drain(in);
        }
    }

    // Parse one complete RESP command frame from `in`; on success pops it,
    // records args, and sends the queued reply. Returns true if a command was
    // consumed.
    bool try_drain(std::string& in) {
        if (in.empty() || in[0] != '*') return false;
        // Parse *N
        const size_t h_end = in.find("\r\n");
        if (h_end == std::string::npos) return false;
        const int n_args = std::atoi(in.substr(1, h_end - 1).c_str());
        if (n_args <= 0) return false;
        size_t pos = h_end + 2;
        std::vector<std::string> args;
        for (int i = 0; i < n_args; ++i) {
            if (pos >= in.size() || in[pos] != '$') return false;
            const size_t l_end = in.find("\r\n", pos);
            if (l_end == std::string::npos) return false;
            const int len =
                std::atoi(in.substr(pos + 1, l_end - pos - 1).c_str());
            const size_t data = l_end + 2;
            if (in.size() < data + static_cast<size_t>(len) + 2) {
                return false;  // incomplete frame — wait for more bytes
            }
            args.push_back(in.substr(data, static_cast<size_t>(len)));
            pos = data + static_cast<size_t>(len) + 2;
        }
        in.erase(0, pos);
        requests.push_back(args);
        if (replies.empty()) return true;
        std::string rep = replies.front();
        replies.pop_front();
        if (rep == "@close") {
            ::shutdown(fd, SHUT_RDWR);
            return true;
        }
        if (rep.rfind("@sleep:", 0) == 0) {
            ::usleep(static_cast<unsigned>(
                         std::atoi(rep.c_str() + 7)) * 1000);
            return true;
        }
        ::send(fd, rep.data(), rep.size(), MSG_NOSIGNAL);
        return true;
    }

    void join() {
        stop.store(true);
        if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
        if (th.joinable()) th.join();
    }
};

struct Pair {
    int cli = -1;
    int srv = -1;
    ~Pair() {
        if (cli >= 0) ::close(cli);
        if (srv >= 0) ::close(srv);
    }
};

Pair socket_pair() {
    Pair p;
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0) {
        p.cli = fds[0];
        p.srv = fds[1];
    }
    return p;
}

exch::RespClientConfig test_cfg() {
    exch::RespClientConfig cfg;
    cfg.host.clear();  // adopted fd — no reconnect target
    cfg.io_timeout_ms = 150;
    cfg.max_attempts = 1;
    return cfg;
}

std::string redis_addr() {
    const char* env = std::getenv("EXC_REDIS_TEST_ADDR");
    return env != nullptr ? std::string(env) : std::string();
}

void split_addr(const std::string& addr, std::string* host, uint16_t* port) {
    const auto colon = addr.rfind(':');
    *host = addr.substr(0, colon);
    *port = static_cast<uint16_t>(
        std::atoi(addr.substr(colon + 1).c_str()));
}

// --- wire-level tests ----------------------------------------------------------

TEST(RespClient, EncodesAndReadsSimpleString) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {"+PONG\r\n"};
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClient c(test_cfg());
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;  // client owns the fd now

    EXPECT_TRUE(c.ping());
    EXPECT_EQ(c.last_status(), exch::RespStatus::Ok);
    peer.join();
    ASSERT_EQ(peer.requests.size(), 1u);
    EXPECT_EQ(peer.requests[0], std::vector<std::string>{"PING"});
}

TEST(RespClient, BulkStringNilIntegerAndError) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {
        "$5\r\nhello\r\n",   // GET present
        "$-1\r\n",           // GET missing  → nil
        ":2000\r\n",         // PTTL
        "-ERR broken\r\n",   // command-level error
    };
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClient c(test_cfg());
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;

    exch::RespValue v;
    ASSERT_TRUE(c.get("k1", &v));
    std::string_view sv;
    ASSERT_TRUE(v.as_string(&sv));
    EXPECT_EQ(sv, "hello");

    ASSERT_TRUE(c.get("missing", &v));
    EXPECT_TRUE(v.is_nil());

    EXPECT_EQ(c.pttl("k1"), 2000);

    ASSERT_TRUE(c.get("k1", &v));  // transport ok, reply is -ERR
    EXPECT_TRUE(v.is_error());
    EXPECT_EQ(v.str, "ERR broken");
    EXPECT_EQ(c.last_status(), exch::RespStatus::ErrReply);

    peer.join();
}

TEST(RespClient, EvalSendsKeysAndArgsAndParsesArray) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {"*2\r\n:1\r\n:7\r\n"};
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClient c(test_cfg());
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;

    exch::RespValue v;
    ASSERT_TRUE(c.eval("return {1,7}", 2, {"k1", "k2", "arg1"}, &v));
    ASSERT_EQ(v.type, exch::RespValue::Type::Array);
    ASSERT_EQ(v.items.size(), 2u);
    int64_t a = 0, b = 0;
    ASSERT_TRUE(v.items[0].as_int(&a));
    ASSERT_TRUE(v.items[1].as_int(&b));
    EXPECT_EQ(a, 1);
    EXPECT_EQ(b, 7);

    peer.join();
    ASSERT_EQ(peer.requests.size(), 1u);
    // EVAL <script> 2 k1 k2 arg1
    const auto& req = peer.requests[0];
    ASSERT_EQ(req.size(), 6u);
    EXPECT_EQ(req[0], "EVAL");
    EXPECT_EQ(req[1], "return {1,7}");
    EXPECT_EQ(req[2], "2");
    EXPECT_EQ(req[3], "k1");
    EXPECT_EQ(req[4], "k2");
    EXPECT_EQ(req[5], "arg1");
}

TEST(RespClient, MsetEncodesKeyValuePairs) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {"+OK\r\n"};
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClient c(test_cfg());
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;

    EXPECT_TRUE(c.mset({{"a", "1"}, {"b", "two"}}));
    peer.join();
    ASSERT_EQ(peer.requests.size(), 1u);
    EXPECT_EQ(peer.requests[0],
              (std::vector<std::string>{"MSET", "a", "1", "b", "two"}));
}

TEST(RespClient, TimeoutIsFailClosed) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {"@sleep:500"};  // peer never answers in time
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClientConfig cfg = test_cfg();
    cfg.io_timeout_ms = 50;
    cfg.max_attempts = 1;
    exch::RespClient c(cfg);
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;

    exch::RespValue v;
    EXPECT_FALSE(c.get("k", &v));              // timed out
    EXPECT_EQ(c.last_status(), exch::RespStatus::Timeout);
    EXPECT_FALSE(c.connected());               // fail-closed: socket dropped
    peer.join();
}

TEST(RespClient, PeerCloseFailsClosed) {
    Pair p = socket_pair();
    ASSERT_GE(p.cli, 0);
    FakePeer peer;
    peer.replies = {"+PONG\r\n", "@close"};
    ASSERT_TRUE(peer.start(p.srv));

    exch::RespClient c(test_cfg());
    ASSERT_TRUE(c.attach(p.cli));
    p.cli = -1;

    EXPECT_TRUE(c.ping());
    exch::RespValue v;
    EXPECT_FALSE(c.get("k", &v));  // peer closed mid-exchange
    EXPECT_FALSE(c.connected());
    // Adopted fd has no reconnect target: a second attempt must fail fast.
    EXPECT_FALSE(c.get("k", &v));
    peer.join();
}

// --- Redis bindings over the scripted peer -------------------------------------
//
// Every RespClient-backed store/refresher takes the client as a non-owning
// seam — attaching it to a socketpair peer lets these tests pin the exact
// command shape on the wire and every fail-closed branch, no Redis needed.

// Connect a client to a fresh socketpair whose peer runs `replies`.
struct Bound {
    Pair pair = socket_pair();
    FakePeer peer;
    exch::RespClient client{test_cfg()};

    ~Bound() { join(); }  // safety net: never leave a joinable thread

    bool start(std::deque<std::string> replies) {
        if (pair.cli < 0) return false;
        peer.replies = std::move(replies);
        if (!peer.start(pair.srv)) return false;
        if (!client.attach(pair.cli)) return false;
        pair.cli = -1;  // client owns the fd now
        return true;
    }
    void join() { peer.join(); }
};

// --- SuspensionRefresher ---------------------------------------------------------

TEST(SuspensionRefresher, NullClientFailsClosed) {
    exch::SuspensionRefresher r(nullptr);
    exch::SuspensionFlags flags;
    EXPECT_FALSE(r.refresh(&flags));
    EXPECT_TRUE(flags.ready());  // an (unverifiable) snapshot landed
    EXPECT_STREQ(flags.scope_for(1, "EURUSD", "FX_MAJOR"),
                 "kill-switch state unverifiable — fail closed");
    EXPECT_FALSE(r.refresh(nullptr));
}

TEST(SuspensionRefresher, AppliesHaltAndOtrKeys) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*3\r\n$14\r\nhalt:account:7\r\n$22\r\nhalt:instrument:EURUSD\r\n"
        "$5\r\nbogus\r\n",
        "*2\r\n$13\r\notr:breach:42\r\n$16\r\notr:breach:index\r\n",
    }));
    exch::SuspensionRefresher r(&b.client);
    exch::SuspensionFlags flags;
    EXPECT_TRUE(r.refresh(&flags));
    ASSERT_TRUE(flags.ready());
    EXPECT_STREQ(flags.scope_for(7, nullptr, nullptr), "ACCOUNT kill-switch active");
    EXPECT_STREQ(flags.scope_for(1, "EURUSD", nullptr), "INSTRUMENT kill-switch active");
    EXPECT_TRUE(flags.otr_breached(42));
    EXPECT_FALSE(flags.otr_breached(7));
    // Clean dims stay open; malformed keys never suspend.
    EXPECT_EQ(flags.scope_for(1, "GBPUSD", "FX_MINOR"), nullptr);
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 2u);
    EXPECT_EQ(b.peer.requests[0], (std::vector<std::string>{"KEYS", "halt:*"}));
    EXPECT_EQ(b.peer.requests[1], (std::vector<std::string>{"KEYS", "otr:breach:*"}));
}

TEST(SuspensionRefresher, ErrorReplyFailsClosed) {
    Bound b;
    ASSERT_TRUE(b.start({"-ERR nope\r\n"}));
    exch::SuspensionRefresher r(&b.client);
    exch::SuspensionFlags flags;
    EXPECT_FALSE(r.refresh(&flags));
    EXPECT_STREQ(flags.scope_for(1, nullptr, nullptr),
                 "kill-switch state unverifiable — fail closed");
    b.join();
}

TEST(SuspensionRefresher, OtrPollFailureFailsClosed) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*1\r\n$11\r\nhalt:global\r\n",  // halt leg clean
        "-ERR blocked\r\n",              // otr leg fails
    }));
    exch::SuspensionRefresher r(&b.client);
    exch::SuspensionFlags flags;
    EXPECT_FALSE(r.refresh(&flags));
    // Failed poll discards the whole snapshot — even the parsed global halt.
    EXPECT_STREQ(flags.scope_for(1, nullptr, nullptr),
                 "kill-switch state unverifiable — fail closed");
    b.join();
}

TEST(SuspensionRefresher, NonArrayAndNonStringItems) {
    // Non-array reply -> unverifiable.
    Bound bad;
    ASSERT_TRUE(bad.start({"+OK\r\n"}));
    exch::SuspensionRefresher rb(&bad.client);
    exch::SuspensionFlags fbad;
    EXPECT_FALSE(rb.refresh(&fbad));
    bad.join();

    // Non-string array items are skipped, not fatal.
    Bound ok;
    ASSERT_TRUE(ok.start({
        "*2\r\n$14\r\nhalt:account:9\r\n:5\r\n",
        "*0\r\n",
    }));
    exch::SuspensionRefresher ro(&ok.client);
    exch::SuspensionFlags fok;
    EXPECT_TRUE(ro.refresh(&fok));
    EXPECT_STREQ(fok.scope_for(9, nullptr, nullptr), "ACCOUNT kill-switch active");
    ok.join();
}

// --- RedisModeStore ------------------------------------------------------------

TEST(RedisModeStore, NullClientFails) {
    exch::RedisModeStore s(nullptr);
    exch::ModeRecord rec;
    EXPECT_FALSE(s.write(rec));
    EXPECT_FALSE(s.read(&rec));
    EXPECT_FALSE(s.read(nullptr));
}

TEST(RedisModeStore, WriteSendsAtomicMset) {
    Bound b;
    ASSERT_TRUE(b.start({"+OK\r\n"}));
    exch::RedisModeStore s(&b.client);
    exch::ModeRecord rec;
    rec.mode = exch::DegradationMode::Throttled;
    rec.entered_at_ms = 1700000000000;
    rec.reason = "venue news";
    EXPECT_TRUE(s.write(rec));
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 1u);
    EXPECT_EQ(b.peer.requests[0],
              (std::vector<std::string>{"MSET", "system:degradation:mode", "Throttled",
                                        "system:degradation:entered_at", "1700000000000",
                                        "system:degradation:reason", "venue news"}));
}

TEST(RedisModeStore, ReadAbsentReadsNormalDefault) {
    Bound b;
    ASSERT_TRUE(b.start({"*3\r\n$-1\r\n$-1\r\n$-1\r\n"}));
    exch::RedisModeStore s(&b.client);
    exch::ModeRecord rec;
    ASSERT_TRUE(s.read(&rec));
    EXPECT_EQ(rec.mode, exch::DegradationMode::Normal);
    EXPECT_EQ(rec.entered_at_ms, 0);
    EXPECT_TRUE(rec.reason.empty());
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 1u);
    EXPECT_EQ(b.peer.requests[0], (std::vector<std::string>{"MGET", "system:degradation:mode",
                                                            "system:degradation:entered_at",
                                                            "system:degradation:reason"}));
}

TEST(RedisModeStore, ReadParsesRecordAndToleratesBadStamp) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*3\r\n$9\r\nThrottled\r\n$13\r\n1700000000000\r\n$4\r\nnews\r\n",
        "*3\r\n$8\r\nReadOnly\r\n$3\r\nabc\r\n$-1\r\n",
    }));
    exch::RedisModeStore s(&b.client);
    exch::ModeRecord rec;
    ASSERT_TRUE(s.read(&rec));
    EXPECT_EQ(rec.mode, exch::DegradationMode::Throttled);
    EXPECT_EQ(rec.entered_at_ms, 1700000000000);
    EXPECT_EQ(rec.reason, "news");
    // A non-numeric entered_at parses to 0 but the read still succeeds —
    // only the mode word is load-bearing for classification.
    ASSERT_TRUE(s.read(&rec));
    EXPECT_EQ(rec.mode, exch::DegradationMode::ReadOnly);
    EXPECT_EQ(rec.entered_at_ms, 0);
    EXPECT_TRUE(rec.reason.empty());
    b.join();
}

TEST(RedisModeStore, ReadForeignModeAndBadShapesFail) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*3\r\n$5\r\nBOGUS\r\n$-1\r\n$-1\r\n",  // unclassifiable mode word
        "*2\r\n$6\r\nNormal\r\n$-1\r\n",        // wrong arity
        "+OK\r\n",                              // not an array
    }));
    exch::RedisModeStore s(&b.client);
    exch::ModeRecord rec;
    EXPECT_FALSE(s.read(&rec));
    EXPECT_FALSE(s.read(&rec));
    EXPECT_FALSE(s.read(&rec));
    b.join();
}

// --- PriceOracleFeedRefresher ---------------------------------------------------

TEST(PriceOracleFeed, ParseRejectsAnythingUnclean) {
    int64_t t = -1;
    EXPECT_TRUE(exch::parse_oracle_price("0", &t));
    EXPECT_EQ(t, 0);
    EXPECT_TRUE(exch::parse_oracle_price("108500000000", &t));
    EXPECT_EQ(t, 108500000000);
    EXPECT_TRUE(exch::parse_oracle_price("-5", &t));
    EXPECT_EQ(t, -5);
    EXPECT_TRUE(exch::parse_oracle_price("9223372036854775807", &t));
    EXPECT_EQ(t, INT64_MAX);
    EXPECT_FALSE(exch::parse_oracle_price("", &t));
    EXPECT_FALSE(exch::parse_oracle_price("-", &t));
    EXPECT_FALSE(exch::parse_oracle_price("12a", &t));
    EXPECT_FALSE(exch::parse_oracle_price(" 5", &t));
    EXPECT_FALSE(exch::parse_oracle_price("+5", &t));
    EXPECT_FALSE(exch::parse_oracle_price("9223372036854775808", &t));  // ovf
    EXPECT_FALSE(exch::parse_oracle_price(std::string(21, '9'), &t));
    EXPECT_FALSE(exch::parse_oracle_price("1", nullptr));
}

TEST(PriceOracleFeedRefresher, NullArgsAndDisconnectedFailClosed) {
    exch::PriceOracleFeed feed;
    exch::PriceOracleFeedRefresher nullc(nullptr, "EURUSD", nullptr);
    EXPECT_FALSE(nullc.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    EXPECT_FALSE(nullc.refresh(nullptr));

    // Client exists but never attached -> not connected -> fail closed.
    exch::RespClient detached(test_cfg());
    exch::PriceOracleFeedRefresher r(&detached, "EURUSD", nullptr);
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
}

TEST(PriceOracleFeedRefresher, AppliesMarkIndexAndAbsentSources) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*4\r\n$12\r\n108500000000\r\n$19\r\n1700000000000000001\r\n"
        "$12\r\n108510000000\r\n$19\r\n1700000000000000002\r\n",
        "*4\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n",
        "*4\r\n$-1\r\n$19\r\n1700000000000000099\r\n$-1\r\n$-1\r\n",
    }));
    std::string owned;
    exch::PriceOracleFeedRefresher r(&b.client, "EURUSD", &owned);
    EXPECT_EQ(owned, "EURUSD");  // storage owns the transient view
    exch::PriceOracleFeed feed;

    ASSERT_TRUE(r.refresh(&feed));
    auto s = feed.snapshot();
    EXPECT_TRUE(s.verifiable);
    EXPECT_EQ(s.mark_ticks, 108500000000);
    EXPECT_EQ(s.mark_ts_ns, 1700000000000000001);
    EXPECT_EQ(s.index_ticks, 108510000000);
    EXPECT_EQ(s.index_ts_ns, 1700000000000000002);

    // All sources absent is legal — verifiable with zeroed fields.
    ASSERT_TRUE(r.refresh(&feed));
    s = feed.snapshot();
    EXPECT_TRUE(s.verifiable);
    EXPECT_EQ(s.mark_ticks, 0);

    // Half-published pair: stamp without price is zeroed coherently.
    ASSERT_TRUE(r.refresh(&feed));
    s = feed.snapshot();
    EXPECT_TRUE(s.verifiable);
    EXPECT_EQ(s.mark_ticks, 0);
    EXPECT_EQ(s.mark_ts_ns, 0);  // orphaned stamp dropped
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 3u);
    EXPECT_EQ(b.peer.requests[0],
              (std::vector<std::string>{"MGET", "oracle:mark:EURUSD", "oracle:mark:EURUSD:ts",
                                        "oracle:index:EURUSD", "oracle:index:EURUSD:ts"}));
}

TEST(PriceOracleFeedRefresher, BadValueAndBadArityFailClosed) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*4\r\n$7\r\ngarbage\r\n$-1\r\n$-1\r\n$-1\r\n",  // unparseable mark
        "*3\r\n$-1\r\n$-1\r\n$-1\r\n",                   // wrong arity
    }));
    exch::PriceOracleFeedRefresher r(&b.client, "EURUSD", nullptr);
    exch::PriceOracleFeed feed;
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    b.join();
}

// --- InstrumentFeedRefresher ----------------------------------------------------

// RESP helpers keep the scripted replies readable. nullptr item = nil bulk.
std::string bulk(std::string_view s) {
    return "$" + std::to_string(s.size()) + "\r\n" + std::string(s) + "\r\n";
}
std::string mget_reply(std::initializer_list<const char*> items) {
    std::string r = "*" + std::to_string(items.size()) + "\r\n";
    for (const char* s : items) r += s == nullptr ? "$-1\r\n" : bulk(s);
    return r;
}

TEST(InstrumentFeedRefresher, RefreshActiveNoAuctionNoMarket) {
    Bound b;
    ASSERT_TRUE(b.start({mget_reply({"ACTIVE", nullptr, nullptr, nullptr})}));
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    const auto s = feed.snapshot();
    EXPECT_TRUE(s.verifiable);
    EXPECT_EQ(s.status, exch::InstrumentStatus::ACTIVE);
    EXPECT_FALSE(s.auction_armed);
    EXPECT_FALSE(s.market_known);
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 1u);
    EXPECT_EQ(
        b.peer.requests[0],
        (std::vector<std::string>{"MGET", "instrument:status:EURUSD", "instrument:auction:EURUSD",
                                  "instrument:auction:EURUSD:result", "market:hours"}));
}

TEST(InstrumentFeedRefresher, AbsentAndUnknownStatusesFailToDraft) {
    Bound b;
    ASSERT_TRUE(b.start({
        mget_reply({nullptr, nullptr, nullptr, nullptr}),
        mget_reply({"GIBBERISH", nullptr, nullptr, nullptr}),
    }));
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    EXPECT_EQ(feed.snapshot().status, exch::InstrumentStatus::DRAFT);
    ASSERT_TRUE(r.refresh(&feed));
    const auto s = feed.snapshot();
    // Unknown status word keeps the round verifiable but fails to DRAFT —
    // never silently ACTIVE.
    EXPECT_TRUE(s.verifiable);
    EXPECT_EQ(s.status, exch::InstrumentStatus::DRAFT);
    b.join();
}

TEST(InstrumentFeedRefresher, ArmedAuctionEvictsStaleResultKey) {
    Bound b;
    ASSERT_TRUE(b.start({
        mget_reply({"ACTIVE", "CALL:12345", "CLEARED", nullptr}),
        ":1\r\n",  // DEL of the stale :result marker
    }));
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    const auto s = feed.snapshot();
    EXPECT_TRUE(s.auction_armed);
    EXPECT_EQ(s.auction_deadline_ns, 12345);
    b.join();
    // A new armed auction with a leftover :result marker must evict it.
    ASSERT_EQ(b.peer.requests.size(), 2u);
    EXPECT_EQ(b.peer.requests[1],
              (std::vector<std::string>{"DEL", "instrument:auction:EURUSD:result"}));
}

TEST(InstrumentFeedRefresher, FlushPublishesClearedResultAndReleasesKey) {
    Bound b;
    ASSERT_TRUE(b.start({
        mget_reply({"ACTIVE", "CALL:999", nullptr, nullptr}),
        "+OK\r\n",  // SET :result CLEARED
        ":1\r\n",   // Lua conditional DEL of the consumed armed value
    }));
    exch::InstrumentFeed feed;
    feed.request_auction_result(999, /*cleared=*/true);
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    EXPECT_EQ(feed.auction_result_pending(), 0);  // request consumed
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 3u);
    EXPECT_EQ(b.peer.requests[1],
              (std::vector<std::string>{"SET", "instrument:auction:EURUSD:result", "CLEARED"}));
    const auto& ev = b.peer.requests[2];
    ASSERT_EQ(ev.size(), 6u);
    EXPECT_EQ(ev[0], "EVAL");
    EXPECT_EQ(ev[2], "1");
    EXPECT_EQ(ev[3], "instrument:auction:EURUSD");
    EXPECT_EQ(ev[4], "CALL:999");
    EXPECT_EQ(ev[5], "EXTEND:999");
}

TEST(InstrumentFeedRefresher, FlushFailedResultKeepsArmedKey) {
    Bound b;
    ASSERT_TRUE(b.start({
        mget_reply({"ACTIVE", "CALL:999", nullptr, nullptr}),
        "+OK\r\n",  // SET :result FAILED — no conditional DEL follows
    }));
    exch::InstrumentFeed feed;
    feed.request_auction_result(999, /*cleared=*/false);
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 2u);
    EXPECT_EQ(b.peer.requests[1],
              (std::vector<std::string>{"SET", "instrument:auction:EURUSD:result", "FAILED"}));
}

TEST(InstrumentFeedRefresher, ParseFaultsMarkUnverifiable) {
    Bound b;
    ASSERT_TRUE(b.start({
        mget_reply({"ACTIVE", "BOGUS:999", nullptr, nullptr}),  // bad auction value
        mget_reply({"ACTIVE", nullptr, nullptr, "{\"open_utc\":\"X\"}"}),
        "*3\r\n$-1\r\n$-1\r\n$-1\r\n",  // wrong arity
    }));
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    b.join();
}

TEST(InstrumentFeedRefresher, MarketHoursProjectIntoSnapshot) {
    Bound b;
    ASSERT_TRUE(b.start(
        {mget_reply({"ACTIVE", nullptr, nullptr,
                     "{\"open_utc\":\"SUN 21:00\",\"close_utc\":\"FRI 22:00\","
                     "\"pre_open_utc\":\"SUN 20:30\",\"overrides\":["
                     "{\"date\":\"2026-12-25\",\"closed\":true},"
                     "{\"date\":\"2026-12-26\",\"open\":\"09:00\",\"close\":\"17:00\"}]}"})}));
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher r(&b.client, "EURUSD");
    ASSERT_TRUE(r.refresh(&feed));
    const auto s = feed.snapshot();
    ASSERT_TRUE(s.verifiable);
    ASSERT_TRUE(s.market_known);
    EXPECT_EQ(s.market.open_sow, 21 * 3600);
    EXPECT_EQ(s.market.pre_open_sow, 20 * 3600 + 30 * 60);
    EXPECT_EQ(s.market.close_sow, 5 * 86400 + 22 * 3600);
    ASSERT_EQ(s.market.override_count, 2u);
    EXPECT_TRUE(s.market.overrides[0].closed);
    EXPECT_EQ(s.market.overrides[1].open_sod, 9 * 3600);
    EXPECT_EQ(s.market.overrides[1].close_sod, 17 * 3600);
    b.join();
}

TEST(InstrumentFeedRefresher, NullAndDisconnectedFailClosed) {
    exch::InstrumentFeed feed;
    exch::InstrumentFeedRefresher nullc(nullptr, "EURUSD");
    EXPECT_FALSE(nullc.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
    exch::RespClient detached(test_cfg());
    exch::InstrumentFeedRefresher r(&detached, "EURUSD");
    EXPECT_FALSE(r.refresh(&feed));
    EXPECT_FALSE(feed.snapshot().verifiable);
}

// --- RedisLeaseStore ------------------------------------------------------------

TEST(RedisLeaseStore, ShardScopedKeysAndBadNodeIds) {
    Bound b;
    ASSERT_TRUE(b.start({}));
    exch::RedisLeaseStore s(&b.client, 5);
    EXPECT_EQ(s.lease_key(), "engine:leader:5");
    bool granted = false;
    uint64_t epoch = 0;
    // Charset violations are rejected before any traffic hits the wire.
    EXPECT_FALSE(s.try_acquire("bad id", 2000, &granted, &epoch));
    EXPECT_EQ(s.heartbeat("bad\"id", 1, 2000, nullptr), exch::LeaseCheck::Error);
    EXPECT_FALSE(s.release("bad id", 1));
    b.join();
    EXPECT_TRUE(b.peer.requests.empty());
}

TEST(RedisLeaseStore, TryAcquireGrantedAndContended) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*2\r\n:1\r\n:42\r\n",  // claimed, epoch 42
        "*2\r\n:0\r\n:43\r\n",  // held by another holder at epoch 43
    }));
    exch::RedisLeaseStore s(&b.client, 5);
    bool granted = false;
    uint64_t epoch = 0;
    ASSERT_TRUE(s.try_acquire("node-1", 2000, &granted, &epoch));
    EXPECT_TRUE(granted);
    EXPECT_EQ(epoch, 42u);
    ASSERT_TRUE(s.try_acquire("node-1", 2000, &granted, &epoch));
    EXPECT_FALSE(granted);
    EXPECT_EQ(epoch, 43u);
    b.join();
    ASSERT_EQ(b.peer.requests.size(), 2u);
    const auto& req = b.peer.requests[0];
    ASSERT_EQ(req.size(), 7u);
    EXPECT_EQ(req[0], "EVAL");
    EXPECT_EQ(req[2], "2");
    EXPECT_EQ(req[3], "engine:leader:5");
    EXPECT_EQ(req[4], "engine:leader:epoch:5");
    EXPECT_EQ(req[5], "node-1");
    EXPECT_EQ(req[6], "2000");
}

TEST(RedisLeaseStore, HeartbeatDecodesAllVerdicts) {
    Bound b;
    ASSERT_TRUE(b.start({
        "*2\r\n:0\r\n:42\r\n",  // Held
        "*2\r\n:1\r\n:43\r\n",  // Superseded — epoch moves forward
        "*2\r\n:2\r\n:-1\r\n",  // Absent
        "*2\r\n:9\r\n:1\r\n",   // unknown code -> Error
        "+OK\r\n",              // wrong shape -> Error
    }));
    exch::RedisLeaseStore s(&b.client, 5);
    uint64_t cur = 0;
    EXPECT_EQ(s.heartbeat("node-1", 42, 2000, &cur), exch::LeaseCheck::Held);
    EXPECT_EQ(cur, 42u);
    EXPECT_EQ(s.heartbeat("node-1", 42, 2000, &cur), exch::LeaseCheck::Superseded);
    EXPECT_EQ(cur, 43u);
    EXPECT_EQ(s.heartbeat("node-1", 42, 2000, &cur), exch::LeaseCheck::Absent);
    EXPECT_EQ(cur, 0u);  // -1 epoch never surfaces
    EXPECT_EQ(s.heartbeat("node-1", 42, 2000, &cur), exch::LeaseCheck::Error);
    EXPECT_EQ(s.heartbeat("node-1", 42, 2000, &cur), exch::LeaseCheck::Error);
    b.join();
    const auto& req = b.peer.requests[0];
    ASSERT_EQ(req.size(), 9u);
    EXPECT_EQ(req[3], "engine:leader:5");
    EXPECT_EQ(req[4], "leader:heartbeat:5");
    EXPECT_EQ(req[5], "node-1");
    EXPECT_EQ(req[6], "42");
    EXPECT_EQ(req[7], "2000");
    EXPECT_EQ(req[8], "15000");  // kLeaderHbKeyTtlMs
}

TEST(RedisLeaseStore, ReleaseIsTokenChecked) {
    Bound b;
    ASSERT_TRUE(b.start({":1\r\n", ":0\r\n"}));
    exch::RedisLeaseStore s(&b.client, 5);
    EXPECT_TRUE(s.release("node-1", 42));
    EXPECT_FALSE(s.release("node-1", 43));  // not ours -> 0 from the script
    b.join();
    const auto& req = b.peer.requests[0];
    ASSERT_EQ(req.size(), 6u);
    EXPECT_EQ(req[0], "EVAL");
    EXPECT_EQ(req[2], "1");
    EXPECT_EQ(req[3], "engine:leader:5");
    EXPECT_EQ(req[4], "node-1");
    EXPECT_EQ(req[5], "42");
}

TEST(RedisLeaseStore, ReadDecodesPresentAbsentAndForeign) {
    const std::string val = exch::format_lease_value(9, "n2");
    Bound b;
    ASSERT_TRUE(b.start({
        "*3\r\n:1\r\n" + bulk(val) + ":1999\r\n",  // present
        "*3\r\n:0\r\n$0\r\n\r\n:-2\r\n",           // absent
        "*3\r\n:1\r\n$7\r\ngarbage\r\n:-1\r\n",    // foreign value
        "*2\r\n:1\r\n$-1\r\n",                     // wrong arity
    }));
    exch::RedisLeaseStore s(&b.client, 5);
    exch::LeaseRecord rec;
    ASSERT_TRUE(s.read(&rec));
    EXPECT_TRUE(rec.present);
    EXPECT_EQ(rec.epoch, 9u);
    EXPECT_EQ(rec.leader, "n2");
    EXPECT_EQ(rec.ttl_ms, 1999);
    ASSERT_TRUE(s.read(&rec));
    EXPECT_FALSE(rec.present);
    EXPECT_EQ(rec.ttl_ms, -2);
    // Unparseable lease state reports absent, never trusted.
    ASSERT_TRUE(s.read(&rec));
    EXPECT_FALSE(rec.present);
    EXPECT_EQ(rec.ttl_ms, -2);
    EXPECT_FALSE(s.read(&rec));
    b.join();
}

TEST(RedisLeaseStore, NullClientFailsEverywhere) {
    exch::RedisLeaseStore s(nullptr, 5);
    // Guard clauses return before touching out-params — callers must only
    // read them on a true return.
    bool granted = true;
    uint64_t epoch = 7;
    EXPECT_FALSE(s.try_acquire("n", 2000, &granted, &epoch));
    EXPECT_FALSE(s.try_acquire("n", 2000, nullptr, &epoch));
    EXPECT_EQ(s.heartbeat("n", 1, 2000, nullptr), exch::LeaseCheck::Error);
    EXPECT_FALSE(s.release("n", 1));
    exch::LeaseRecord rec;
    EXPECT_FALSE(s.read(&rec));
    EXPECT_FALSE(s.read(nullptr));
}

// --- live tests (gated) ---------------------------------------------------------

class LiveResp : public ::testing::Test {
protected:
    void SetUp() override {
        addr_ = redis_addr();
        if (addr_.empty()) {
            GTEST_SKIP() << "set EXC_REDIS_TEST_ADDR=host:port";
        }
        split_addr(addr_, &cfg_.host, &cfg_.port);
        cfg_.connect_timeout_ms = 1000;
        cfg_.io_timeout_ms = 1000;
        client_ = std::make_unique<exch::RespClient>(cfg_);
        ASSERT_TRUE(client_->connect()) << "redis unreachable at " << addr_;
        ASSERT_TRUE(client_->ping());
    }
    void TearDown() override {
        if (client_) client_->disconnect();
    }
    std::string addr_;
    exch::RespClientConfig cfg_;
    std::unique_ptr<exch::RespClient> client_;
};

TEST_F(LiveResp, SetGetPttlDelRoundTrip) {
    const std::string key = "test:resp:" + std::to_string(::getpid());
    ASSERT_TRUE(client_->del(key) >= 0);
    ASSERT_TRUE(client_->set_px(key, "v42", 60'000));

    exch::RespValue v;
    ASSERT_TRUE(client_->get(key, &v));
    std::string_view sv;
    ASSERT_TRUE(v.as_string(&sv));
    EXPECT_EQ(sv, "v42");

    const int64_t ttl = client_->pttl(key);
    EXPECT_GT(ttl, 0);
    EXPECT_LE(ttl, 60'000);

    EXPECT_EQ(client_->del(key), 1);
    ASSERT_TRUE(client_->get(key, &v));
    EXPECT_TRUE(v.is_nil());
}

TEST_F(LiveResp, EvalExecutesLuaAtomically) {
    const std::string key = "test:resp:eval:" + std::to_string(::getpid());
    ASSERT_TRUE(client_->del(key) >= 0);
    exch::RespValue v;
    ASSERT_TRUE(client_->eval(
        "redis.call('SET', KEYS[1], ARGV[1]); return redis.call('GET', KEYS[1])",
        1, {key, "lua-wrote"}, &v));
    std::string_view sv;
    ASSERT_TRUE(v.as_string(&sv));
    EXPECT_EQ(sv, "lua-wrote");
    EXPECT_EQ(client_->del(key), 1);
}

TEST_F(LiveResp, ReconnectsAfterPeerDrop) {
    ASSERT_TRUE(client_->ping());
    client_->disconnect();
    EXPECT_FALSE(client_->connected());
    // execute() reconnects automatically (max_attempts >= 2).
    EXPECT_TRUE(client_->ping());
    EXPECT_TRUE(client_->connected());
}

}  // namespace
