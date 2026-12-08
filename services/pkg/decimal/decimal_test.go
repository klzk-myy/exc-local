package decimal

import "testing"

func TestScaledRoundTrip(t *testing.T) {
	// Wire values are int64 counts of 10^-8 units (spec §5.3): a Decimal
	// ↔ int64 round-trip must be exact for on-scale values.
	for _, scaled := range []int64{0, 1, -1, 110_000_000, 123_456_789, -9_876_543_210} {
		got := Scaled(NewFromScaled(scaled))
		if got != scaled {
			t.Fatalf("Scaled(NewFromScaled(%d)) = %d", scaled, got)
		}
	}
}

func TestScaledTruncatesBeyondEightDecimals(t *testing.T) {
	// Truncate toward zero, never round — fractional pipettes drop.
	d := MustFromString("1.234567891") // 9th decimal
	if got := Scaled(d); got != 123_456_789 {
		t.Fatalf("Scaled(1.234567891) = %d, want 123456789", got)
	}
	neg := MustFromString("-1.234567891")
	if got := Scaled(neg); got != -123_456_789 {
		t.Fatalf("Scaled(-1.234567891) = %d, want -123456789 (toward zero)", got)
	}
}

func TestScaleFactorMatchesScale(t *testing.T) {
	if ScaleFactor != 100_000_000 {
		t.Fatalf("ScaleFactor = %d, want 10^8", ScaleFactor)
	}
	one := NewFromScaled(ScaleFactor)
	if !one.Equal(One) {
		t.Fatalf("NewFromScaled(10^8) = %s, want 1", one)
	}
}

func TestParseFacades(t *testing.T) {
	// NewFromString returns an error on malformed input — never a
	// half-parsed value.
	d, err := NewFromString("1.23456789")
	if err != nil || !d.Equal(MustFromString("1.23456789")) {
		t.Fatalf("NewFromString valid: %v %s", err, d)
	}
	if _, err := NewFromString("not-a-number"); err == nil {
		t.Fatal("NewFromString accepted malformed input")
	}
	// The panic variants are for constants/tests only — both must panic.
	for name, fn := range map[string]func(string) Decimal{
		"MustFromString":    MustFromString,
		"RequireFromString": RequireFromString,
	} {
		func() {
			defer func() {
				if recover() == nil {
					t.Fatalf("%s did not panic on malformed input", name)
				}
			}()
			fn("%%bogus%%")
		}()
	}
	// New is d = v · 10^exp (shopspring semantics).
	if got := New(125, -2); !got.Equal(MustFromString("1.25")) {
		t.Fatalf("New(125,-2) = %s, want 1.25", got)
	}
	if got := NewFromInt(-42); !got.Equal(MustFromString("-42")) {
		t.Fatalf("NewFromInt(-42) = %s", got)
	}
	// NewFromFloat is statistics-only — still must round-trip exactly
	// for representable values.
	if got := NewFromFloat(2.5); !got.Equal(MustFromString("2.5")) {
		t.Fatalf("NewFromFloat(2.5) = %s", got)
	}
	// Constants stay pinned.
	if !Zero.IsZero() || !One.Equal(MustFromString("1")) {
		t.Fatal("Zero/One constants drifted")
	}
}

func TestMinMaxAbsDiv(t *testing.T) {
	a, b := MustFromString("1.5"), MustFromString("2.5")
	if !Min(a, b).Equal(a) || !Min(b, a).Equal(a) {
		t.Fatal("Min wrong")
	}
	if !Max(a, b).Equal(b) || !Max(b, a).Equal(b) {
		t.Fatal("Max wrong")
	}
	if !Abs(MustFromString("-3.25")).Equal(MustFromString("3.25")) {
		t.Fatal("Abs wrong")
	}
	if !Abs(a).Equal(a) {
		t.Fatal("Abs of positive must be identity")
	}
	if got := Div(MustFromString("1"), MustFromString("4")); !got.Equal(MustFromString("0.25")) {
		t.Fatalf("Div(1,4) = %s, want 0.25", got)
	}
}
