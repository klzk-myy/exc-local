-- 010_marts.sql — semantic rollups for the BI/exec surface.
--
-- Three daily marts over the analytics base tables:
--   mart_daily_symbol_volume     — per (day, symbol) tape roll-up
--   mart_daily_account_activity  — per (day, account, side) participation
--   mart_daily_income            — per (day, currency, income_type) ledger roll-up
--
-- DECISION: REFRESHABLE materialized views, not insert-triggered MVs.
-- `trades` is ReplacingMergeTree keyed by (symbol, trade_id, event_seq):
-- re-ingested versions are extra INSERTs, and an insert-MV would sum
-- every version — permanently inflating volumes (observed live: four
-- versions of one trade). A REFRESH rebuild re-SELECTs the source, so
-- each mart applies the same trade_id dedupe the recon ch_ohlcv leg
-- uses (argMax on `ver`). income_ledger is append-only but the mart is
-- refreshed identically for uniformity and dead-simple backfill —
-- refresh = full rebuild, no separate seed step.
--
-- Cadence: hourly (dev data volume makes the rebuild trivial; the
-- refresh SQL is a single deduped GROUP BY per mart). Tables are plain
-- MergeTree — rows arrive complete from the refresh, nothing to merge-sum.
-- Retention matches the sources: 5y (§16.2, §19.12).

CREATE TABLE IF NOT EXISTS exchange_analytics.mart_daily_symbol_volume
(
    day            Date,
    symbol         LowCardinality(String),
    trades         UInt64,
    volume         Decimal(38, 8),
    quote_volume   Decimal(38, 8),
    buy_volume     Decimal(38, 8),   -- aggressor_side = 'BUY'
    sell_volume    Decimal(38, 8),   -- aggressor_side = 'SELL'
    maker_accounts UInt64,           -- distinct maker_account_id
    taker_accounts UInt64,           -- distinct taker_account_id
    first_ts       DateTime64(3, 'UTC'),
    last_ts        DateTime64(3, 'UTC'),
    vwap           Decimal(38, 8)    -- sum(price*qty)/sum(qty), 0 when flat
)
ENGINE = MergeTree()
PARTITION BY toYYYYMM(day)
ORDER BY (symbol, day)
TTL day + INTERVAL 5 YEAR;

CREATE MATERIALIZED VIEW IF NOT EXISTS exchange_analytics.mv_daily_symbol_volume
REFRESH EVERY 1 HOUR
TO exchange_analytics.mart_daily_symbol_volume
AS SELECT
    toDate(ts)                             AS day,
    symbol,
    count()                                AS trades,
    sum(qty)                               AS volume,
    sum(qty * price)                       AS quote_volume,
    sumIf(qty, aggressor_side = 'BUY')     AS buy_volume,
    sumIf(qty, aggressor_side = 'SELL')    AS sell_volume,
    uniqExact(maker_account_id)            AS maker_accounts,
    uniqExact(taker_account_id)            AS taker_accounts,
    min(ts)                                AS first_ts,
    max(ts)                                AS last_ts,
    if(sum(qty) > 0, toDecimal128(sum(qty * price) / sum(qty), 8),
       toDecimal128(0, 8)) AS vwap
FROM (
    SELECT trade_id,
           argMax(ts, ver)             AS ts,
           argMax(symbol, ver)         AS symbol,
           argMax(maker_account_id, ver) AS maker_account_id,
           argMax(taker_account_id, ver) AS taker_account_id,
           argMax(qty, ver)            AS qty,
           argMax(price, ver)          AS price,
           argMax(aggressor_side, ver) AS aggressor_side
    FROM exchange_analytics.trades
    GROUP BY trade_id
)
GROUP BY day, symbol;

-- Per-account participation: each deduped trade contributes once to its
-- maker side and once to its taker side (maker = buy per 002_trades.sql
-- caveat; self-trades therefore count twice — same-account fills are
-- legitimately two-sided participation).
CREATE TABLE IF NOT EXISTS exchange_analytics.mart_daily_account_activity
(
    day          Date,
    account_id   Int64,
    side         LowCardinality(String),  -- 'MAKER'|'TAKER'
    trades       UInt64,
    volume       Decimal(38, 8),
    quote_volume Decimal(38, 8),
    symbols      UInt64,
    first_ts     DateTime64(3, 'UTC'),
    last_ts      DateTime64(3, 'UTC')
)
ENGINE = MergeTree()
PARTITION BY toYYYYMM(day)
ORDER BY (account_id, day, side)
TTL day + INTERVAL 5 YEAR;

CREATE MATERIALIZED VIEW IF NOT EXISTS exchange_analytics.mv_daily_account_activity
REFRESH EVERY 1 HOUR
TO exchange_analytics.mart_daily_account_activity
AS WITH dedup AS (
    SELECT trade_id,
           argMax(ts, ver)               AS ts,
           argMax(symbol, ver)           AS symbol,
           argMax(maker_account_id, ver) AS maker_account_id,
           argMax(taker_account_id, ver) AS taker_account_id,
           argMax(qty, ver)              AS qty,
           argMax(price, ver)            AS price
    FROM exchange_analytics.trades
    GROUP BY trade_id
), sided AS (
    SELECT toDate(ts) AS day, maker_account_id AS account_id,
           'MAKER' AS side, trade_id, symbol, qty, price, ts
    FROM dedup
    UNION ALL
    SELECT toDate(ts), taker_account_id,
           'TAKER', trade_id, symbol, qty, price, ts
    FROM dedup
)
SELECT
    day,
    account_id,
    side,
    count()              AS trades,
    sum(qty)             AS volume,
    sum(qty * price)     AS quote_volume,
    uniqExact(symbol)    AS symbols,
    min(ts)              AS first_ts,
    max(ts)              AS last_ts
FROM sided
GROUP BY day, account_id, side;

-- Income ledger roll-up: the house-revenue view (COMMISSION / REBATE /
-- SWAP_ROLLOVER / FUNDING_FEE / TRADE_FILL…). ledger_entry_id is unique
-- per posting so dedupe is exact.
CREATE TABLE IF NOT EXISTS exchange_analytics.mart_daily_income
(
    day         Date,
    currency    FixedString(3),
    income_type LowCardinality(String),
    entries     UInt64,
    amount      Decimal(38, 8),  -- signed net for the bucket
    accounts    UInt64
)
ENGINE = MergeTree()
PARTITION BY toYYYYMM(day)
ORDER BY (income_type, currency, day)
TTL day + INTERVAL 5 YEAR;

CREATE MATERIALIZED VIEW IF NOT EXISTS exchange_analytics.mv_daily_income
REFRESH EVERY 1 HOUR
TO exchange_analytics.mart_daily_income
AS SELECT
    toDate(posted_at)        AS day,
    currency,
    income_type,
    count()                  AS entries,
    sum(amount)              AS amount,
    uniqExact(account_id)    AS accounts
FROM (
    SELECT ledger_entry_id,
           argMax(posted_at, ledger_entry_id)  AS posted_at,
           argMax(account_id, ledger_entry_id) AS account_id,
           argMax(currency, ledger_entry_id)   AS currency,
           argMax(income_type, ledger_entry_id) AS income_type,
           argMax(amount, ledger_entry_id)     AS amount
    FROM exchange_analytics.income_ledger
    GROUP BY ledger_entry_id
)
GROUP BY day, currency, income_type;
