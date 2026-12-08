/**
 * consoles-api — wire parsers narrow unknown payloads without fabricating
 * fields; wrappers assert the exact admin routes/bodies they emit.
 */
import { describe, expect, it, vi } from 'vitest';

import type { BoundAdminApi } from '@/lib/env';
import { ApiError } from '@/lib/api';

import {
  createLP,
  decideKyc,
  escalateHold,
  grantBinding,
  listBindings,
  listDeadLetters,
  listHolds,
  listKycPending,
  listLPs,
  listRoles,
  lpScorecard,
  parseBinding,
  parseDeadLetter,
  parseHold,
  parseLP,
  parseScorecard,
  parseSubmission,
  placeHold,
  releaseHold,
  retransmitDeadLetter,
  revokeBinding,
  updateLP,
} from './consoles-api';

interface Call {
  method: string;
  path: string;
  body?: unknown;
  query?: unknown;
}

function stubApi(routes: Record<string, unknown>) {
  const calls: Call[] = [];
  const hit = (method: string, path: string, body?: unknown, query?: unknown) => {
    calls.push({ method, path, body, query });
    const r = routes[`${method} ${path}`];
    if (r === undefined) throw new Error(`unstubbed ${method} ${path}`);
    return r;
  };
  const api = {
    env: 'dev' as const,
    get: vi.fn((path: string, query?: never) =>
      Promise.resolve(hit('GET', path, undefined, query)),
    ),
    post: vi.fn((path: string, body?: unknown) => Promise.resolve(hit('POST', path, body))),
    put: vi.fn((path: string, body?: unknown) => Promise.resolve(hit('PUT', path, body))),
    delete: vi.fn((path: string) => Promise.resolve(hit('DELETE', path))),
  } as unknown as BoundAdminApi;
  return { api, calls };
}

describe('KYC queue', () => {
  it('parseSubmission keeps known fields and drops bad rows', () => {
    expect(
      parseSubmission({
        id: 7,
        account_id: 1001,
        requested_tier: 'T1',
        status: 'PENDING_REVIEW',
        jurisdiction: 'GB',
        risk_score: 12,
        submitted_at: 't',
        sla_due_at: 's',
      }),
    ).toEqual({
      id: 7,
      accountId: 1001,
      requestedTier: 'T1',
      status: 'PENDING_REVIEW',
      jurisdiction: 'GB',
      riskScore: 12,
      submittedAt: 't',
      slaDueAt: 's',
    });
    expect(parseSubmission({ id: 1 })).toBeNull(); // no account_id
    expect(parseSubmission('x')).toBeNull();
    expect(parseSubmission({ id: 1, account_id: 2 })?.riskScore).toBeNull();
  });

  it('listKycPending maps the envelope and filters unparseable rows', async () => {
    const { api, calls } = stubApi({
      'GET /admin/kyc/pending': {
        submissions: [{ id: 1, account_id: 9 }, { account_id: 3 }, 'junk'],
      },
    });
    const rows = await listKycPending(api);
    expect(rows).toHaveLength(1);
    expect(rows[0]?.accountId).toBe(9);
    expect(calls[0]).toMatchObject({ method: 'GET', path: '/admin/kyc/pending' });
    // A non-envelope response reads as an empty queue, not a crash.
    const { api: api2 } = stubApi({ 'GET /admin/kyc/pending': 'garbage' });
    expect(await listKycPending(api2)).toEqual([]);
  });

  it('decideKyc posts approve vs reject with reason', async () => {
    const { api, calls } = stubApi({
      'POST /admin/kyc/7/approve': {},
      'POST /admin/kyc/7/reject': {},
    });
    await decideKyc(api, 7, true);
    await decideKyc(api, 7, false, 'bad docs');
    expect(calls[1]).toMatchObject({
      method: 'POST',
      path: '/admin/kyc/7/reject',
      body: { reason: 'bad docs' },
    });
    expect(calls[0]?.body).toEqual({});
  });
});

describe('webhook DLQ', () => {
  it('parseDeadLetter accepts delivery_id | string id | numeric id', () => {
    expect(parseDeadLetter({ delivery_id: 'd1' })?.id).toBe('d1');
    expect(parseDeadLetter({ id: 'd2' })?.id).toBe('d2');
    expect(parseDeadLetter({ id: 9 })?.id).toBe('9');
    expect(parseDeadLetter({})).toBeNull();
    const d = parseDeadLetter({
      delivery_id: 'd1',
      event: 'fill',
      status: 'DEAD',
      attempts: 4,
      last_status_code: 502,
      last_error: 'upstream',
    });
    expect(d).toMatchObject({ attempts: 4, lastStatusCode: 502, lastError: 'upstream' });
  });

  it('listDeadLetters sends limit=200 and filters rows', async () => {
    const { api, calls } = stubApi({
      'GET /admin/webhooks/dead-letters': { dead_letters: [{ delivery_id: 'x' }, {}] },
    });
    const rows = await listDeadLetters(api);
    expect(rows).toHaveLength(1);
    expect(calls[0]?.query).toEqual({ limit: '200' });
  });

  it('retransmitDeadLetter posts the retransmit route', async () => {
    const { api, calls } = stubApi({ 'POST /admin/webhooks/dead-letters/abc/retransmit': {} });
    await retransmitDeadLetter(api, 'abc');
    expect(calls[0]?.path).toBe('/admin/webhooks/dead-letters/abc/retransmit');
  });
});

describe('LP entities', () => {
  it('parseLP takes lp_id or id; parseScorecard requires lp_id', () => {
    expect(parseLP({ lp_id: 3, name: 'X', connection_type: 'FIX' })).toMatchObject({
      lpId: 3,
      connectionType: 'FIX',
    });
    expect(parseLP({ id: 4, name: 'Y' })?.lpId).toBe(4);
    expect(parseLP({ lp_id: 3 })).toBeNull();
    expect(parseScorecard({ lp_id: 3, window: '1h', fill_ratio: 0.5, stale: true })).toMatchObject({
      fillRatio: 0.5,
      stale: true,
    });
    expect(parseScorecard({ window: '1h' })).toBeNull();
    expect(parseScorecard('x')).toBeNull();
    expect(parseScorecard({ lp_id: 1 })?.avgResponseMs).toBeNull();
  });

  it('listLPs reads the liquidity_providers envelope', async () => {
    const { api } = stubApi({
      'GET /admin/liquidity-providers': {
        liquidity_providers: [{ lp_id: 1, name: 'A' }, { name: 'noid' }],
      },
    });
    expect(await listLPs(api)).toEqual([{ lpId: 1, name: 'A', status: '', connectionType: '' }]);
    const { api: api2 } = stubApi({ 'GET /admin/liquidity-providers': null });
    expect(await listLPs(api2)).toEqual([]);
  });

  it('createLP emits snake_case body and throws on malformed reply', async () => {
    const { api, calls } = stubApi({
      'POST /admin/liquidity-providers': { lp_id: 8, name: 'LP8' },
    });
    const lp = await createLP(api, {
      name: 'LP8',
      connectionType: 'FIX',
      stalenessTimeoutMs: 500,
    });
    expect(lp.lpId).toBe(8);
    expect(calls[0]?.body).toEqual({
      name: 'LP8',
      connection_type: 'FIX',
      staleness_timeout_ms: 500,
    });

    const { api: bad } = stubApi({ 'POST /admin/liquidity-providers': { nope: 1 } });
    await expect(createLP(bad, { name: 'x', connectionType: 'FIX' })).rejects.toThrow(ApiError);
    // staleness omitted when undefined
    const { api: api2, calls: c2 } = stubApi({
      'POST /admin/liquidity-providers': { lp_id: 9, name: 'Z' },
    });
    await createLP(api2, { name: 'Z', connectionType: 'REST' });
    expect(c2[0]?.body).toEqual({ name: 'Z', connection_type: 'REST' });
  });

  it('updateLP uses the collection-update shape and omits empty fields', async () => {
    const { api, calls } = stubApi({
      'PUT /admin/liquidity-providers': { lp_id: 8, name: 'LP8', status: 'ACTIVE' },
    });
    const lp = await updateLP(api, { lpId: 8, status: 'ACTIVE' });
    expect(lp.status).toBe('ACTIVE');
    expect(calls[0]?.body).toEqual({ lp_id: 8, status: 'ACTIVE' });
    const { api: api2, calls: c2 } = stubApi({
      'PUT /admin/liquidity-providers': { lp_id: 8, name: 'LP8' },
    });
    await updateLP(api2, { lpId: 8, reason: '' }); // empty reason omitted
    expect(c2[0]?.body).toEqual({ lp_id: 8 });
  });

  it('lpScorecard sends the window query and rejects malformed replies', async () => {
    const { api, calls } = stubApi({
      'GET /admin/liquidity-providers/8/scorecard': { lp_id: 8, window: '1h' },
    });
    const sc = await lpScorecard(api, 8);
    expect(sc.window).toBe('1h');
    expect(calls[0]?.query).toEqual({ window: '1h' });
    const { api: bad } = stubApi({ 'GET /admin/liquidity-providers/8/scorecard': {} });
    await expect(lpScorecard(bad, 8)).rejects.toThrow(ApiError);
  });
});

describe('RBAC bindings', () => {
  it('parseBinding requires id + user_id + role', () => {
    expect(
      parseBinding({ id: 1, user_id: 2, role: 'Risk Manager', status: 'ACTIVE' }),
    ).toMatchObject({ id: 1, userId: 2, role: 'Risk Manager' });
    expect(parseBinding({ id: 1, user_id: 2 })).toBeNull();
    expect(parseBinding(null)).toBeNull();
  });

  it('listRoles accepts string[], {name}[] or the items key', async () => {
    const { api } = stubApi({
      'GET /admin/roles': { roles: ['Admin', { name: 'Auditor' }, 5, {}] },
    });
    expect(await listRoles(api)).toEqual(['Admin', 'Auditor']);
    const { api: a2 } = stubApi({ 'GET /admin/roles': { items: ['X'] } });
    expect(await listRoles(a2)).toEqual(['X']);
    const { api: a3 } = stubApi({ 'GET /admin/roles': { roles: 'nope' } });
    expect(await listRoles(a3)).toEqual([]);
  });

  it('grantBinding submits the dual-control payload; revoke posts reason', async () => {
    const { api, calls } = stubApi({
      'POST /admin/bindings': { dual_control: 'required' },
      'POST /admin/bindings/4/revoke': {},
    });
    await grantBinding(api, { userId: 2, role: 'Auditor', expiresInSeconds: 60, reason: 'ok' });
    expect(calls[0]?.body).toEqual({
      user_id: 2,
      role: 'Auditor',
      expires_in_seconds: 60,
      reason: 'ok',
    });
    await revokeBinding(api, 4, 'done');
    expect(calls[1]).toMatchObject({ path: '/admin/bindings/4/revoke', body: { reason: 'done' } });
  });

  it('listBindings filters the envelope', async () => {
    const { api } = stubApi({
      'GET /admin/bindings': {
        bindings: [{ id: 1, user_id: 2, role: 'Auditor' }, { id: 3 }],
      },
    });
    expect(await listBindings(api)).toHaveLength(1);
  });
});

describe('compliance holds', () => {
  it('parseHold reads trigger_source|trigger and requires hold_id+account_id', () => {
    expect(
      parseHold({
        hold_id: 'H1',
        account_id: 5,
        trigger_source: 'ML',
        sla_breached: true,
        placed_by: 7,
      }),
    ).toMatchObject({ holdId: 'H1', trigger: 'ML', slaBreached: true, placedBy: 7 });
    expect(parseHold({ hold_id: 'H2', account_id: 5, trigger: 'MANUAL' })?.trigger).toBe('MANUAL');
    expect(parseHold({ account_id: 5 })).toBeNull();
    expect(parseHold({ hold_id: 'H' })).toBeNull();
  });

  it('listHolds passes status+limit; placeHold omits empty optionals', async () => {
    const { api, calls } = stubApi({
      'GET /admin/compliance/holds': { holds: [{ hold_id: 'H1', account_id: 5 }, {}] },
      'POST /admin/compliance/holds': {},
    });
    expect(await listHolds(api, 'REVIEW')).toHaveLength(1);
    expect(calls[0]?.query).toEqual({ status: 'REVIEW', limit: '200' });

    await placeHold(api, {
      accountId: 5,
      reason: 'watch',
      trigger: '',
      evidenceRef: '',
      highConfidence: true,
    });
    expect(calls[1]?.body).toEqual({
      account_id: 5,
      reason: 'watch',
      high_confidence: true,
    });
  });

  it('release + escalate post the documented bodies', async () => {
    const { api, calls } = stubApi({
      'POST /admin/compliance/holds/H1/release': {},
      'POST /admin/compliance/holds/H1/escalate': {},
    });
    await releaseHold(api, 'H1', 42, 'approved');
    expect(calls[0]?.body).toEqual({ approver_id: 42, reason: 'approved' });
    await escalateHold(api, 'H1', 'sar', 'filed');
    expect(calls[1]?.body).toEqual({ disposition: 'sar', reason: 'filed' });
  });
});
