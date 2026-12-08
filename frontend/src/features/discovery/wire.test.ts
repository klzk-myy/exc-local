import { describe, expect, it } from 'vitest';

import { bboMid, observablePrice, tickerClose } from './wire';

describe('bboMid', () => {
  it('returns the midpoint of a two-sided quote', () => {
    expect(bboMid({ bid: '1.0850', ask: '1.0852' })).toBeCloseTo(1.0851);
    expect(bboMid({ bid: 1.2, ask: 1.4 })).toBeCloseTo(1.3);
  });
  it('rejects missing, non-numeric and non-positive quotes', () => {
    expect(bboMid(null)).toBeNull();
    expect(bboMid('x')).toBeNull();
    expect(bboMid({ bid: '1.0' })).toBeNull();
    expect(bboMid({ bid: 'abc', ask: '1.0' })).toBeNull();
    expect(bboMid({ bid: '0', ask: '1.0' })).toBeNull();
    expect(bboMid({ bid: '1.0', ask: '-1' })).toBeNull();
    expect(bboMid({ bid: 'NaN', ask: '1.0' })).toBeNull();
  });
});

describe('tickerClose', () => {
  it('returns a positive close', () => {
    expect(tickerClose({ close: '1.1001' })).toBeCloseTo(1.1001);
    expect(tickerClose({ close: 2.5 })).toBe(2.5);
  });
  it('rejects absent, zero or unparseable closes', () => {
    expect(tickerClose({})).toBeNull();
    expect(tickerClose({ close: '0' })).toBeNull();
    expect(tickerClose({ close: 'x' })).toBeNull();
    expect(tickerClose(42)).toBeNull();
  });
});

describe('observablePrice', () => {
  it('prefers bbo mid, then ticker close, then trade price', () => {
    expect(observablePrice({ bid: '1.0', ask: '1.4', close: '9', price: '8' })).toBeCloseTo(1.2);
    expect(observablePrice({ close: '1.09', price: '8' })).toBeCloseTo(1.09);
    expect(observablePrice({ price: '1.07' })).toBeCloseTo(1.07);
    expect(observablePrice({ bid: '1.0' })).toBeNull(); // no ask, no close, no price
    expect(observablePrice(null)).toBeNull();
    expect(observablePrice({ price: 'junk' })).toBeNull();
  });
});
