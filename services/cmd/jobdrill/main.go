// Command jobdrill forces the daily/scheduled job RunOnce bodies that
// have no admin-API trigger — the dev/ops equivalent of waiting for the
// UTC slot. Same wiring as the gateway's runDailyUTC fleet; every job
// is idempotent (UNIQUE upserts / checksum-gated / lock-deduped), so a
// forced run replays the scheduled one harmlessly.
//
//	jobdrill vip        — VIP tier recalculation (equity snaps + tiers)
//	jobdrill erp        — ERP nightly bundle (EXC_ERP_DROP_DIR/webhook)
//	jobdrill tb         — trial balance + GL recon checks (yesterday)
//	jobdrill rts27      — RTS27 daily-stats materialization (yesterday)
//	jobdrill dep        — depreciation hourly sweep (retail leveraged)
//	jobdrill rollover   — Tom-Next roll for today (sheet pull + accrual)
//	jobdrill swappull   — swap-rate sheet pull only (no accrual)
//	jobdrill confrep    — re-issue GENERATED confirmations whose doc blob
//	                      is missing (MarkAdjusted → version+1, v1 retained)
//
// Env: EXC_POSTGRES_DSN (required) · EXC_REDIS_ADDR (required) ·
// EXC_REDIS_PASSWORD / EXC_REDIS_DB · EXC_ERP_DROP_DIR or
// EXC_ERP_WEBHOOK_URL (erp subcommand) · EXC_CLICKHOUSE_DSN (rts27) ·
// EXC_REPORTS_S3_BUCKET + EXC_S3_* + EXC_DOCS_SECRET (confrep).
package main

import (
	"context"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"exchange/internal/analytics"
	"exchange/internal/compliance"
	"exchange/internal/nats"
	"exchange/internal/objectstore"
	"exchange/internal/oracle"
	"exchange/internal/oracle/rates"
	excredis "exchange/internal/redis"
	"exchange/internal/settlement"
)

func main() {
	if err := run(); err != nil {
		fmt.Fprintf(os.Stderr, "jobdrill: %v\n", err)
		os.Exit(1)
	}
}

func run() error {
	if len(os.Args) < 2 {
		return fmt.Errorf("usage: jobdrill <vip|erp|tb|rts27|dep|rollover|swappull>")
	}
	ctx := context.Background()
	pool, err := pgxpool.New(ctx, os.Getenv("EXC_POSTGRES_DSN"))
	if err != nil {
		return fmt.Errorf("pg pool: %w", err)
	}
	defer pool.Close()
	dbn, _ := strconv.Atoi(os.Getenv("EXC_REDIS_DB"))
	rdb := excredis.New(os.Getenv("EXC_REDIS_ADDR"), os.Getenv("EXC_REDIS_PASSWORD"), dbn)
	defer rdb.Close()

	switch os.Args[1] {
	case "vip":
		return jobVIP(ctx, pool, rdb)
	case "erp":
		return jobERP(ctx, pool)
	case "tb":
		return jobTB(ctx, pool)
	case "rts27":
		return jobRTS27(ctx, pool)
	case "dep":
		return jobDep(ctx, pool, rdb)
	case "rollover":
		return jobRollover(ctx, pool, rdb)
	case "swappull":
		return jobSwapPull(ctx, pool, rdb)
	case "confrep":
		return jobConfRepair(ctx, pool)
	default:
		return fmt.Errorf("unknown job %q", os.Args[1])
	}
}

// jobConfRepair re-issues GENERATED trade confirmations whose document
// blob is missing from the report store — the failure mode of rows
// written while the store was the in-process MemFileStore (a restart
// loses the blob; the row stays GENERATED and the delivery sweep 404s
// on it forever). MarkAdjusted is the designed repair: the v1 row flips
// ADJUSTED (retained for the MiFID trail), a version+1 document is
// rendered into the durable store, and the delivery sweep picks the v2
// up normally. Rows whose blob exists are left untouched.
func jobConfRepair(ctx context.Context, pool *pgxpool.Pool) error {
	bucket := os.Getenv("EXC_REPORTS_S3_BUCKET")
	if bucket == "" {
		return fmt.Errorf("EXC_REPORTS_S3_BUCKET required")
	}
	oc, err := objectstore.NewDev(ctx, objectstore.ConfigFromEnv(bucket, os.Getenv))
	if err != nil {
		return fmt.Errorf("object store: %w", err)
	}
	files := &analytics.S3FileStore{Client: oc, Prefix: "reports"}
	cipher := analytics.NewDocCipher([]byte(os.Getenv("EXC_DOCS_SECRET")))
	if cipher == nil {
		return fmt.Errorf("EXC_DOCS_SECRET required")
	}
	svc, err := analytics.NewConfirmationService(pool, files)
	if err != nil {
		return err
	}
	svc.SetDocCipher(cipher)

	rows, err := pool.Query(ctx, `
		SELECT DISTINCT trade_id, file_ref FROM trade_confirmations
		 WHERE status = 'GENERATED' ORDER BY trade_id`)
	if err != nil {
		return err
	}
	type stale struct {
		tradeID int64
		ref     string
	}
	var missing []stale
	for rows.Next() {
		var s stale
		if err := rows.Scan(&s.tradeID, &s.ref); err != nil {
			rows.Close()
			return err
		}
		if _, err := files.Get(ctx, s.ref+".pdf"); err != nil {
			missing = append(missing, s)
		}
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return err
	}
	repaired := map[int64]int{}
	var errs []string
	for _, s := range missing {
		issued, err := svc.MarkAdjusted(ctx, s.tradeID)
		if err != nil {
			errs = append(errs, fmt.Sprintf("trade %d: %v", s.tradeID, err))
			continue
		}
		repaired[s.tradeID] = len(issued)
	}
	fmt.Printf("confrep: checked missing=%d trades_repaired=%d errors=%d\n",
		len(missing), len(repaired), len(errs))
	for _, e := range errs {
		fmt.Printf("  %s\n", e)
	}
	return nil
}

// jobVIP forces the VIP tier recalculation — the gateway's 00:05 UTC
// runDailyUTC slot ("vip-tiers").
func jobVIP(ctx context.Context, pool *pgxpool.Pool, rdb *excredis.Client) error {
	eng := settlement.NewVipEngine(
		settlement.NewPgVipStore(pool, &settlement.RedisUsdConverter{Rdb: rdb}),
		settlement.NewRedisVipCache(rdb), nil)
	rep, err := eng.RunOnce(ctx)
	if err != nil {
		return err
	}
	fmt.Printf("vip: masters=%d members=%d changed=%d errors=%d\n",
		rep.Masters, rep.Members, rep.Changed, len(rep.Errors))
	for _, e := range rep.Errors {
		fmt.Printf("  account %d: %v\n", e.AccountID, e.Err)
	}
	return nil
}

// jobERP forces the nightly ERP bundle (gateway "erp-export" 01:30 UTC).
func jobERP(ctx context.Context, pool *pgxpool.Pool) error {
	var adapter analytics.ERPAdapter
	switch {
	case os.Getenv("EXC_ERP_WEBHOOK_URL") != "":
		adapter = &analytics.WebhookAdapter{URL: os.Getenv("EXC_ERP_WEBHOOK_URL")}
	case os.Getenv("EXC_ERP_DROP_DIR") != "":
		adapter = &analytics.SFTPDropAdapter{
			Dir:      os.Getenv("EXC_ERP_DROP_DIR"),
			Endpoint: os.Getenv("EXC_ERP_SFTP_ENDPOINT")}
	default:
		return fmt.Errorf("EXC_ERP_WEBHOOK_URL or EXC_ERP_DROP_DIR required")
	}
	tb, err := analytics.NewTrialBalanceService(pool)
	if err != nil {
		return fmt.Errorf("trial balance svc: %w", err)
	}
	svc, err := analytics.NewERPBatchService(pool, adapter, tb)
	if err != nil {
		return err
	}
	d, err := analytics.NewERPNightlyJob(svc).RunOnce(ctx)
	if err != nil {
		return err
	}
	fmt.Printf("erp: run=%s seq=%d status=%s files=%d ref=%s\n",
		d.RunID, d.Seq, d.Status, d.FileCount, d.DeliveryRef)
	return nil
}

// jobTB forces the daily trial balance (gateway "trial-balance" 00:15 UTC).
func jobTB(ctx context.Context, pool *pgxpool.Pool) error {
	svc, err := analytics.NewTrialBalanceService(pool)
	if err != nil {
		return err
	}
	day := time.Now().UTC().Truncate(24 * time.Hour).Add(-24 * time.Hour)
	tb, checks, err := analytics.NewDailyTrialBalanceJob(svc).RunOnce(ctx, day)
	if err != nil {
		return err
	}
	fmt.Printf("tb: day=%s currencies=%d checks=%d\n",
		day.Format("2006-01-02"), len(tb.Currencies), len(checks))
	for _, c := range checks {
		if !c.OK {
			fmt.Printf("  VARIANCE %s %s %s\n", c.Name, c.Currency, c.Variance.String())
		}
	}
	return nil
}

// jobRTS27 forces yesterday's daily-stats materialization (the admin
// POST /admin/bestexec/rts27/materialize path — same service).
func jobRTS27(ctx context.Context, pool *pgxpool.Pool) error {
	ch, err := analytics.Dial(ctx, analytics.ConfigFromEnv())
	if err != nil {
		return fmt.Errorf("clickhouse: %w", err)
	}
	defer func() { _ = ch.Close() }()
	svc, err := compliance.NewRTS27Service(pool, ch, nil)
	if err != nil {
		return err
	}
	day := time.Now().UTC().Add(-24 * time.Hour)
	n, err := svc.MaterializeDay(ctx, day)
	if err != nil {
		return err
	}
	fmt.Printf("rts27: day=%s rows=%d\n", day.Format("2006-01-02"), n)
	return nil
}

// jobDep forces the retail-leveraged depreciation sweep (the gateway's
// hourly depSvc.Start interval — notifier is a log sink; the drill
// proves the threshold/episode pipeline, not delivery).
func jobDep(ctx context.Context, pool *pgxpool.Pool, rdb *excredis.Client) error {
	svc, err := analytics.NewDepreciationService(analytics.DepreciationDeps{
		Marks:     oracle.NewProvider(rdb.Client),
		Positions: analytics.NewPgDepreciationPositionSource(pool),
		Episodes:  analytics.NewPgDepreciationStore(pool),
		Notifier:  logNotifier{},
		Logf:      func(f string, a ...any) { fmt.Printf("  "+f+"\n", a...) },
	})
	if err != nil {
		return err
	}
	res, err := svc.HourlyJob(ctx)
	if err != nil {
		return err
	}
	fmt.Printf("dep: evaluated=%d notified=%d errors=%d\n",
		res.Evaluated, res.Notified, len(res.Errors))
	return nil
}

// jobRollover forces today's Tom-Next roll — the session-seam RunOnce
// path, including the swap-sheet pull (rollover_runs dedup keeps the
// scheduled fire a no-op afterwards).
func jobRollover(ctx context.Context, pool *pgxpool.Pool, rdb *excredis.Client) error {
	rsvc, err := rolloverSvc(ctx, pool, rdb)
	if err != nil {
		return err
	}
	rep, err := rsvc.RunOnce(ctx, time.Now())
	if err != nil {
		return err
	}
	fmt.Printf("rollover: run=%d rolled=%d scanned=%d skipped=%t %q errors=%d\n",
		rep.RunID, rep.PositionsRolled, rep.PositionsScanned,
		rep.Skipped, rep.SkipReason, len(rep.Errors))
	return nil
}

// jobSwapPull refreshes only the swap_rates sheet — the pre-accrual
// leg in isolation (same OracleSwapRateFeed the rollover binds).
func jobSwapPull(ctx context.Context, pool *pgxpool.Pool, rdb *excredis.Client) error {
	ing, err := swapIngester(pool, rdb)
	if err != nil {
		return err
	}
	rep, err := ing.PullOnce(ctx)
	if err != nil {
		return err
	}
	fmt.Printf("swappull: fetched=%d stored=%d rejected=%d\n",
		rep.Fetched, rep.Stored, len(rep.Rejected))
	for _, r := range rep.Rejected {
		fmt.Printf("  rejected %s: %s\n", r.Symbol, r.Reason)
	}
	return nil
}

func rolloverSvc(ctx context.Context, pool *pgxpool.Pool, rdb *excredis.Client) (*settlement.RolloverService, error) {
	cal, err := settlement.LoadCalendar(ctx, pool)
	if err != nil {
		return nil, fmt.Errorf("calendar: %w", err)
	}
	// Accrual journals carry wallet Effects — the poster needs the same
	// NATS BalanceChanged dispatch the gateway binds (nil pub would
	// fail closed on the first rolled position).
	var pub settlement.Publisher
	if nc, nerr := nats.Connect(ctx, nats.DefaultConfig(
		strings.Split(envOr("EXC_NATS_URLS", "nats://127.0.0.1:4222"), ",")), nil); nerr == nil {
		// One-shot CLI — process exit owns the close; deferring here
		// would drop the publisher before the rollover body runs.
		pub = settlement.NatsPublisher{JS: nc.JetStream()}
	} else {
		return nil, fmt.Errorf("nats: %w", nerr)
	}
	ledgerSvc, err := settlement.NewLedgerService(pool, rdb, pub)
	if err != nil {
		return nil, fmt.Errorf("ledger: %w", err)
	}
	store := settlement.NewPgSwapRateStore(pool)
	eng, err := settlement.NewSwapEngine(store, store, cal, ledgerSvc, pub, nil, nil)
	if err != nil {
		return nil, fmt.Errorf("swap engine: %w", err)
	}
	swapFees, ferr := settlement.NewSwapFreeFeeService(pool, ledgerSvc)
	if ferr != nil {
		return nil, fmt.Errorf("swap-free fees: %w", ferr)
	}
	rsvc, err := settlement.NewRolloverService(pool, eng, cal, swapFees, rdb)
	if err != nil {
		return nil, err
	}
	ing, err := swapIngester(pool, rdb)
	if err == nil {
		rsvc.SheetPull = func(ctx context.Context) error {
			_, perr := ing.PullOnce(ctx)
			return perr
		}
	}
	return rsvc, nil
}

func swapIngester(pool *pgxpool.Pool, rdb *excredis.Client) (*settlement.SwapRateIngester, error) {
	store := settlement.NewPgSwapRateStore(pool)
	return settlement.NewSwapRateIngester(
		settlement.OracleSwapRateFeed{
			Rates: rates.NewStore(rdb.Client),
			Pairs: func(ctx context.Context) ([]string, error) {
				rows, err := pool.Query(ctx,
					`SELECT symbol FROM instruments WHERE status='ACTIVE' ORDER BY symbol`)
				if err != nil {
					return nil, err
				}
				defer rows.Close()
				var out []string
				for rows.Next() {
					var s string
					if err := rows.Scan(&s); err != nil {
						return nil, err
					}
					out = append(out, s)
				}
				return out, rows.Err()
			},
		}, store, store, nil)
}

type logNotifier struct{}

func (logNotifier) Notify(_ context.Context, userID int64, event string,
	payload map[string]any) (int, error) {
	fmt.Printf("  notify user=%d event=%s %v\n", userID, event, payload)
	return 1, nil
}

func envOr(k, def string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return def
}
