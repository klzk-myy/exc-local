// Row-scanner unit tests — every scanX helper decodes a fixed column
// order into the domain struct, with NULL-able columns arriving as
// pointer slots. A fake row feeds exact values in order so scanner
// branches (nullable deref, JSON unmarshal defaults) are covered without
// a live database.
package venue

import (
	"encoding/json"
	"errors"
	"reflect"
	"testing"
	"time"
)

// fakeRow assigns vals[i] into dest[i] in order; nil assigns the zero
// value (NULL column → nil pointer).
type fakeRow struct {
	vals []any
	err  error
}

func (r fakeRow) Scan(dest ...any) error {
	if r.err != nil {
		return r.err
	}
	if len(dest) != len(r.vals) {
		return errors.New("fakeRow: column count mismatch")
	}
	for i, d := range dest {
		dv := reflect.ValueOf(d).Elem()
		if r.vals[i] == nil {
			dv.Set(reflect.Zero(dv.Type()))
			continue
		}
		dv.Set(reflect.ValueOf(r.vals[i]))
	}
	return nil
}

func TestScanIntervention(t *testing.T) {
	now := time.Now().UTC()
	instID, liftedAt := int64(42), now.Add(-time.Hour)
	row := fakeRow{vals: []any{
		int64(7), "TRADING_HALT", &instID, nil, nil, "ACTIVE",
		"fat-finger guard", json.RawMessage(`{"window":"5m"}`),
		int64(9), now, nil, &liftedAt,
	}}
	v, err := scanIntervention(row)
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if v.InterventionID != 7 || v.Kind != "TRADING_HALT" || v.Status != "ACTIVE" {
		t.Fatalf("wrong decode: %+v", v)
	}
	if v.InstrumentID == nil || *v.InstrumentID != 42 {
		t.Fatal("instrument_id nullable decode failed")
	}
	if v.MemberID != nil || v.AccountID != nil || v.LiftedBy != nil {
		t.Fatal("NULL columns must stay nil")
	}
	if v.LiftedAt == nil || !v.LiftedAt.Equal(liftedAt) {
		t.Fatal("lifted_at decode failed")
	}
	if _, err := scanIntervention(fakeRow{err: errors.New("boom")}); err == nil {
		t.Fatal("scan error must propagate")
	}
}

func TestScanCase(t *testing.T) {
	now := time.Now().UTC()
	mid, closedBy := int64(11), int64(5)
	outcome := "FINED"
	row := fakeRow{vals: []any{
		int64(3), "VC-2026-11-1", "DISCIPLINARY", &mid, nil,
		"spoofing pattern", "SANCTIONED", &outcome,
		json.RawMessage(`{"fine_usd":25000}`), int64(8), now, &closedBy, &now,
	}}
	c, err := scanCase(row)
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if c.CaseRef != "VC-2026-11-1" || c.Status != "SANCTIONED" || c.Outcome != "FINED" {
		t.Fatalf("wrong decode: %+v", c)
	}
	if c.MemberID == nil || *c.MemberID != 11 || c.AccountID != nil {
		t.Fatal("member/account nullable decode failed")
	}
	// NULL outcome stays empty — no fabricated disposition.
	blank := fakeRow{vals: []any{
		int64(4), "VC-2026-0-2", "INVESTIGATION", nil, nil,
		"watch", "OPEN", nil, json.RawMessage(`{}`),
		int64(1), now, nil, nil,
	}}
	c2, err := scanCase(blank)
	if err != nil || c2.Outcome != "" {
		t.Fatalf("NULL outcome must stay empty, got %q err=%v", c2.Outcome, err)
	}
}

func TestScanRulebook(t *testing.T) {
	now := time.Now().UTC()
	eff, approvedBy, approvedAt := now.Add(24*time.Hour), int64(3), now
	row := fakeRow{vals: []any{
		int64(1), "MARKET_CONDUCT", "global", "v7",
		"s3://rules/v7", "PENDING_REGULATOR", true, "FILED",
		"ESMA-2026-001", 30, false, json.RawMessage(`{"scope":"fx"}`),
		&eff, &approvedBy, &approvedAt, nil, nil, nil,
		int64(9), now, now,
	}}
	r, err := scanRulebook(row)
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if r.RequiresRegulator != true || r.NoticePeriodDays != 30 ||
		r.RegulatorFilingRef != "ESMA-2026-001" {
		t.Fatalf("wrong decode: %+v", r)
	}
	if r.EffectiveFrom == nil || r.ApprovedBy == nil || *r.ApprovedBy != 3 {
		t.Fatal("nullable decode failed")
	}
	if r.FiledAt != nil || r.ActivatedAt != nil || r.FiledBy != nil {
		t.Fatal("NULL regulatory timestamps must stay nil")
	}
}

func TestScanMember(t *testing.T) {
	now := time.Now().UTC()
	review, susAt, jur, susReason := now.AddDate(0, 6, 0), now, "EU", "dd breach"
	row := fakeRow{vals: []any{
		int64(12), "Acme Liquidity LP", "549300ABCDEFGH123499",
		"ACTIVE", "DEA",
		[]byte(`["SPOT","FORWARD"]`), []byte(`["LD4"]`),
		"PASSED", json.RawMessage(`{"dd":"ok"}`), "ADMITTED",
		&review, true, &susAt, &susReason,
		json.RawMessage(`{"rulebook":"v7"}`), &jur,
		nil, nil, nil, now, now,
	}}
	m, err := scanMember(row)
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if m.LegalName != "Acme Liquidity LP" || m.AccessModel != "DEA" {
		t.Fatalf("wrong decode: %+v", m)
	}
	if len(m.ApprovedProducts) != 2 || m.ApprovedProducts[1] != "FORWARD" {
		t.Fatalf("products JSON decode: %+v", m.ApprovedProducts)
	}
	if len(m.ApprovedPorts) != 1 || m.ApprovedPorts[0] != "LD4" {
		t.Fatalf("ports JSON decode: %+v", m.ApprovedPorts)
	}
	if m.Jurisdiction != "EU" || m.SuspensionReason != "dd breach" || !m.Suspended {
		t.Fatal("nullable/jurisdiction decode failed")
	}
	// Malformed JSON columns degrade to empty lists — scanner never fails
	// on a corrupt array payload (read-side pessimism).
	bad := fakeRow{vals: []any{
		int64(1), "X", "L", "S", "M", []byte(`{nope`), []byte(`{nope`),
		"S", json.RawMessage(`{}`), "P", nil, false, nil, nil,
		json.RawMessage(`{}`), nil, nil, nil, nil, now, now,
	}}
	m2, err := scanMember(bad)
	if err != nil || len(m2.ApprovedProducts) != 0 || len(m2.ApprovedPorts) != 0 {
		t.Fatalf("corrupt arrays must degrade to empty, got %+v err=%v", m2, err)
	}
}

func TestScanPrereq(t *testing.T) {
	now := time.Now().UTC()
	evBy := int64(77)
	ref := "doc://evidence/1"
	row := fakeRow{vals: []any{
		int64(5), "DUE_DILIGENCE", "member", true, "EVIDENCED",
		"annual dd pack", &ref, &evBy, &now, nil, int64(1), now, now,
	}}
	p, err := scanPrereq(row)
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if p.EvidenceRef != "doc://evidence/1" || p.EvidencedBy == nil || *p.EvidencedBy != 77 {
		t.Fatalf("evidence decode failed: %+v", p)
	}
	if p.ExpiresAt != nil {
		t.Fatal("NULL expires_at must stay nil")
	}
	// NULL evidence_ref leaves the string empty.
	blank := fakeRow{vals: []any{
		int64(6), "LICENSE", "member", true, "MISSING",
		"", nil, nil, nil, nil, int64(1), now, now,
	}}
	p2, err := scanPrereq(blank)
	if err != nil || p2.EvidenceRef != "" {
		t.Fatalf("NULL evidence_ref must stay empty, got %q", p2.EvidenceRef)
	}
}

func TestDeref(t *testing.T) {
	v := int64(9)
	if deref(nil) != 0 || deref(&v) != 9 {
		t.Fatal("deref contract broken")
	}
}
