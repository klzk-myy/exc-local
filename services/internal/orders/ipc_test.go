package orders

import "testing"

// Regression: pending-confirmation first-win semantics (spec §27
// submit-ack gate). A marketable order sweeping multiple price levels
// emits one TradeFill per level — all naming the aggressor — inside a
// single consumer drain batch, long before the waiter goroutine clears
// its MarkActive write and the deferred deregister runs. The registry
// documented "first resolution wins" but resolved in place: the second
// resolution closed an already-closed channel (panic swallowed by the
// consumer decode guard as a fake "malformed" frame) and clobbered the
// verdict true->false — a partially-filled IOC could surface to the
// client as ORDER_REJECTED.

// TestResolveSubmitDoubleResolutionNoPanic — two fill verdicts for one
// order arriving before deregistration must not panic; the second must
// report no-op (first-win consumed the entry).
func TestResolveSubmitDoubleResolutionNoPanic(t *testing.T) {
	p := newPendingConfirms()
	ps := p.registerSubmit(42)

	if !p.resolveSubmit(42, true, 7) {
		t.Fatal("first resolution should report a live waiter")
	}
	// Second fill of the sweep, same drain batch — pre-fix this panicked
	// with close of closed channel.
	if p.resolveSubmit(42, true, 8) {
		t.Fatal("second resolution must lose — entry consumed first-win")
	}

	select {
	case <-ps.done:
	default:
		t.Fatal("done must be closed by the first resolution")
	}
}

// TestResolveSubmitVerdictNotClobbered — IOC partial fill: fill verdict
// (accepted=true) lands first, then the cancel-remainder echo arrives
// (accepted=false) before the waiter reads. The echo is a terminal
// read-model event, not a submit verdict — accepted must stay true.
func TestResolveSubmitVerdictNotClobbered(t *testing.T) {
	p := newPendingConfirms()
	ps := p.registerSubmit(43)

	p.resolveSubmit(43, true, 11)  // TradeFill leg — positive proof
	p.resolveSubmit(43, false, 0)  // IocRemainder cancel echo, same batch

	if !ps.accepted.Load() {
		t.Fatal("verdict clobbered: accepted flipped false by a late cancel echo")
	}
	if ps.walSeq.Load() != 11 {
		t.Fatalf("walSeq clobbered: got %d want 11", ps.walSeq.Load())
	}
}

// TestResolveSubmitAfterDeregister — resolution landing after the waiter
// already left (timeout path) is a no-op, never a panic.
func TestResolveSubmitAfterDeregister(t *testing.T) {
	p := newPendingConfirms()
	p.registerSubmit(44)
	p.deregisterSubmit(44)
	if p.resolveSubmit(44, true, 1) {
		t.Fatal("resolution after deregister must report no waiter")
	}
}

// TestResolveCancelDoubleEcho — the cancel path shares the structure:
// an engine expiry echo racing a user-cancel echo must not double-close.
func TestResolveCancelDoubleEcho(t *testing.T) {
	p := newPendingConfirms()
	pc := p.register(45)

	if !p.resolve(45) {
		t.Fatal("first cancel resolution should report a live waiter")
	}
	if p.resolve(45) {
		t.Fatal("second cancel resolution must lose — entry consumed first-win")
	}

	select {
	case <-pc.done:
	default:
		t.Fatal("done must be closed by the first resolution")
	}
	if !pc.succeeded.Load() {
		t.Fatal("cancel success flag must be set by the first resolution")
	}
}

// TestResolveSubmitLateEchoStillReadModel — after first-win consumption,
// further verdicts resolve nothing but must not corrupt the winner's state.
func TestResolveSubmitLateEchoStillReadModel(t *testing.T) {
	p := newPendingConfirms()
	ps := p.registerSubmit(46)

	p.resolveSubmit(46, true, 21)      // OrderAck wins
	p.resolveSubmit(46, true, 22)      // sweep fill leg 2
	p.resolveSubmit(46, true, 23)      // sweep fill leg 3
	p.resolveSubmit(46, false, 0)      // remainder cancel echo

	if !ps.accepted.Load() || ps.walSeq.Load() != 21 {
		t.Fatalf("winner state mutated: accepted=%v walSeq=%d",
			ps.accepted.Load(), ps.walSeq.Load())
	}
}
