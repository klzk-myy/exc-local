import { afterEach, describe, expect, it, vi } from 'vitest';

import { IDEMPOTENCY_KEY_HEADER, newIdempotencyKey, withIdempotencyKey } from './idempotency';

const V4 = /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/;

afterEach(() => {
  vi.unstubAllGlobals();
});

describe('newIdempotencyKey', () => {
  it('mints RFC 4122 v4 keys via crypto.randomUUID', () => {
    const key = newIdempotencyKey();
    expect(key).toMatch(V4);
    expect(newIdempotencyKey()).not.toBe(key);
  });

  it('falls back to getRandomValues with v4 variant/version bits', () => {
    const real = globalThis.crypto;
    vi.stubGlobal('crypto', {
      getRandomValues: real.getRandomValues.bind(real),
    });
    expect(newIdempotencyKey()).toMatch(V4);
  });

  it('fails loudly when the crypto API is absent', () => {
    vi.stubGlobal('crypto', undefined);
    expect(() => newIdempotencyKey()).toThrow('crypto API unavailable');
  });
});

describe('withIdempotencyKey', () => {
  it('sets the wire header and preserves existing headers', () => {
    const h = withIdempotencyKey({ Authorization: 'Bearer t' }, 'key-1');
    expect(h).toEqual({ Authorization: 'Bearer t', [IDEMPOTENCY_KEY_HEADER]: 'key-1' });
  });
  it('mints a fresh key and defaults the header bag', () => {
    const h = withIdempotencyKey();
    expect(h[IDEMPOTENCY_KEY_HEADER]).toMatch(V4);
    expect(Object.keys(h)).toHaveLength(1);
  });
});
