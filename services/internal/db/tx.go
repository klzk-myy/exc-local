package db

import (
	"context"
	"errors"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	excerrors "exchange/pkg/errors"
)

// IsRetryableConflict reports whether err is a Postgres conflict that a
// whole-transaction retry can converge — unique violation (23505),
// serialization failure (40001), deadlock (40P01) per spec §5.40.
// errors.As unwraps excerrors.Wrap'd causes, so wrapped PgErrors classify
// correctly.
func IsRetryableConflict(err error) bool {
	var pgErr *pgconn.PgError
	if errors.As(err, &pgErr) {
		return pgErr.Code == "23505" || pgErr.Code == "40001" || pgErr.Code == "40P01"
	}
	return false
}

// InSerializableTx runs fn inside one SERIALIZABLE transaction on connSrc
// (a *pgxpool.Pool or an already-checked-out *pgxpool.Conn — pass a conn
// holding a session advisory lock for lock-before-BEGIN serialization),
// retrying the whole transaction on retryable conflicts (max 3 attempts
// per spec §5.40). fn must be replay-safe: everything it writes lives in
// the transaction. Non-retryable errors (coded business rejections)
// return immediately. Exhaustion surfaces the standard
// TRANSACTION_CONFLICT_RETRY_EXHAUSTED code (503, spec §23) wrapping the
// last conflict cause.
func InSerializableTx(ctx context.Context, connSrc interface {
	BeginTx(context.Context, pgx.TxOptions) (pgx.Tx, error)
}, fn func(tx pgx.Tx) error) error {
	_, err := InSerializableTx1(ctx, connSrc, func(tx pgx.Tx) (struct{}, error) {
		return struct{}{}, fn(tx)
	})
	return err
}

// BeginTxer is the store-seam shape some packages expose (BeginTx(ctx)
// opens the store's mandated isolation — SERIALIZABLE for funding per
// spec §14.6). InSerializableTxOn runs the §5.40 retry ladder on that
// seam without widening the store interface.
type BeginTxer interface {
	BeginTx(context.Context) (pgx.Tx, error)
}

// InSerializableTxOn is InSerializableTx for BeginTxer seams — the
// store's own BeginTx contract supplies the isolation level.
func InSerializableTxOn(ctx context.Context, src BeginTxer, fn func(tx pgx.Tx) error) error {
	var lastErr error
	for attempt := 1; attempt <= 3; attempt++ {
		tx, err := src.BeginTx(ctx)
		if err != nil {
			return err
		}
		if err = fn(tx); err == nil {
			if err = tx.Commit(ctx); err == nil {
				return nil
			}
		}
		_ = tx.Rollback(ctx)
		lastErr = err
		if !IsRetryableConflict(err) {
			return err
		}
	}
	return excerrors.Wrap("TRANSACTION_CONFLICT_RETRY_EXHAUSTED",
		"serializable transaction failed after 3 attempts", lastErr)
}

// InSerializableTx1 is InSerializableTx for functions producing a result —
// the committed attempt's value returns; on failure the last attempt's
// (usually zero) value accompanies the error.
func InSerializableTx1[T any](ctx context.Context, connSrc interface {
	BeginTx(context.Context, pgx.TxOptions) (pgx.Tx, error)
}, fn func(tx pgx.Tx) (T, error)) (T, error) {
	var lastErr error
	for attempt := 1; attempt <= 3; attempt++ {
		tx, err := connSrc.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.Serializable})
		if err != nil {
			var zero T
			return zero, err
		}
		v, ferr := fn(tx)
		if ferr == nil {
			if err = tx.Commit(ctx); err == nil {
				return v, nil
			}
			ferr = err
		}
		_ = tx.Rollback(ctx)
		lastErr = ferr
		if !IsRetryableConflict(ferr) {
			return v, ferr
		}
	}
	var zero T
	return zero, excerrors.Wrap("TRANSACTION_CONFLICT_RETRY_EXHAUSTED",
		"serializable transaction failed after 3 attempts", lastErr)
}
