/**
 * admin-settlement/api — netting/SSI/rail/statement seams: wire-shape
 * assertions plus the tolerant PascalCase|snake_case parsers.
 */
import { describe, expect, it, vi } from 'vitest';

import type { BoundAdminApi } from '@/lib/env';

import {
  bustBatch,
  dispatchBatch,
  evaluateRail,
  fetchBatchLines,
  fetchNettingBatches,
  fetchRailSchedules,
  fetchSsis,
  registerSsi,
  resolveSuspense,
  revokeSsi,
  rollInstruction,
  routeSuspense,
  runNetting,
  settleBatch,
} from './api';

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
    return routes[`${method} ${path}`];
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

describe('netting batches', () => {
  it('fetchNettingBatches maps snake_case and PascalCase rows', async () => {
    const { api, calls } = stubApi({
      'GET /admin/settlement/netting/batches': {
        batches: [
          {
            id: 1,
            counterparty_account_id: 9,
            currency: 'USD',
            value_date: 'd',
            status: 'OPEN',
            line_count: 2,
          },
          {
            ID: 2,
            CounterpartyAccountID: 10,
            Currency: 'EUR',
            ValueDate: 'e',
            Status: 'SETTLED',
            LineCount: 0,
          },
          'junk-row',
        ],
      },
    });
    const rows = await fetchNettingBatches(api);
    expect(rows).toHaveLength(3);
    expect(rows[0]).toMatchObject({ id: 1, counterpartyAccountId: 9, status: 'OPEN' });
    expect(rows[1]).toMatchObject({ id: 2, counterpartyAccountId: 10, status: 'SETTLED' });
    expect(rows[2]?.id).toBe(0); // malformed rows still surface with defaults
    expect(calls[0]?.query).toEqual({ limit: '100' });
    // status filter is only sent when non-empty
    await fetchNettingBatches(api, 'OPEN');
    expect(calls[1]?.query).toEqual({ status: 'OPEN', limit: '100' });
  });

  it('fetchBatchLines reads the lines array', async () => {
    const { api } = stubApi({
      'GET /admin/settlement/netting/batches/5/lines': { lines: [{ id: 1 }] },
    });
    expect(await fetchBatchLines(api, 5)).toEqual([{ id: 1 }]);
    const { api: a2 } = stubApi({ 'GET /admin/settlement/netting/batches/5/lines': {} });
    expect(await fetchBatchLines(a2, 5)).toEqual([]);
  });

  it('run/dispatch/settle/bust post the documented bodies', async () => {
    const { api, calls } = stubApi({
      'POST /admin/settlement/netting/run': {},
      'POST /admin/settlement/netting/batches/5/dispatch': {},
      'POST /admin/settlement/netting/batches/5/settle': {},
      'POST /admin/settlement/netting/batches/5/bust': {},
    });
    await runNetting(api, { counterpartyAccountId: 9, currency: 'USD', valueDate: '2026-01-05' });
    expect(calls[0]?.body).toEqual({
      counterparty_account_id: 9,
      currency: 'USD',
      value_date: '2026-01-05',
    });
    await dispatchBatch(api, 5, 'SWIFT');
    expect(calls[1]?.body).toEqual({ rail: 'SWIFT' });
    await settleBatch(api, 5, 'CONF-9');
    expect(calls[2]?.body).toEqual({ confirmation_ref: 'CONF-9' });
    await bustBatch(api, 5, [11, 12], 'break');
    expect(calls[3]?.body).toEqual({ instruction_ids: [11, 12], reason: 'break' });
  });
});

describe('SSI registry', () => {
  it('fetchSsis maps both casing conventions', async () => {
    const { api, calls } = stubApi({
      'GET /admin/settlement/ssi': {
        ssis: [
          {
            id: 1,
            account_id: 2,
            currency: 'USD',
            nostro_or_beneficiary_ref: 'R1',
            bic: 'BK',
            is_default: true,
          },
          { ID: 3, AccountID: 4, Currency: 'EUR', NostroOrBeneficiaryRef: 'R2', Revoked: true },
        ],
      },
    });
    const rows = await fetchSsis(api, 2);
    expect(rows[0]).toMatchObject({ ref: 'R1', isDefault: true });
    expect(rows[1]).toMatchObject({ id: 3, ref: 'R2', revoked: true });
    expect(calls[0]?.query).toEqual({ account_id: '2' });
  });

  it('registerSsi + revokeSsi + suspense + roll emit the contract bodies', async () => {
    const { api, calls } = stubApi({
      'POST /admin/settlement/ssi': {},
      'POST /admin/settlement/ssi/4/revoke': {},
      'POST /admin/settlement/suspense/route': {},
      'POST /admin/settlement/suspense/9/resolve': {},
      'POST /admin/settlement/instructions/12/roll': {},
    });
    await registerSsi(api, {
      accountId: 1,
      bankAccountId: 2,
      currency: 'USD',
      ref: 'REF',
      bic: 'BIC',
      isDefault: true,
    });
    expect(calls[0]?.body).toEqual({
      account_id: 1,
      bank_account_id: 2,
      currency: 'USD',
      nostro_or_beneficiary_ref: 'REF',
      bic: 'BIC',
      is_default: true,
    });
    await revokeSsi(api, 4);
    expect(calls[1]?.path).toBe('/admin/settlement/ssi/4/revoke');
    await routeSuspense(api, {
      bankTxId: 't',
      rail: 'SWIFT',
      currency: 'USD',
      amount: '10',
      originatorName: 'n',
      originatorAccount: 'a',
      reference: 'r',
    });
    expect(calls[2]?.body).toMatchObject({ bank_tx_id: 't', originator_name: 'n' });
    await resolveSuspense(api, 9, 'RELEASE_TO_CLIENT', 'ok');
    expect(calls[3]?.body).toEqual({ action: 'RELEASE_TO_CLIENT', notes: 'ok' });
    await rollInstruction(api, 12);
    expect(calls[4]?.path).toBe('/admin/settlement/instructions/12/roll');
  });
});

describe('rail schedules', () => {
  it('fetchRailSchedules tolerates a missing envelope', async () => {
    const { api } = stubApi({
      'GET /admin/settlement/rail-schedules': { schedules: [{ rail: 'SWIFT' }] },
    });
    expect(await fetchRailSchedules(api)).toEqual([{ rail: 'SWIFT' }]);
    const { api: a2 } = stubApi({ 'GET /admin/settlement/rail-schedules': 'x' });
    expect(await fetchRailSchedules(a2)).toEqual([]);
  });

  it('evaluateRail drops an empty `at` rather than sending ""', async () => {
    const { api, calls } = stubApi({
      'POST /admin/settlement/rail-schedules/evaluate': { open: true },
    });
    await evaluateRail(api, { rail: 'SWIFT', currency: 'USD', at: '' });
    expect(calls[0]?.body).toEqual({ rail: 'SWIFT', currency: 'USD', at: undefined });
    await evaluateRail(api, { rail: 'FedNow', currency: 'USD', at: '2026-01-05T09:00:00Z' });
    expect(calls[1]?.body).toEqual({
      rail: 'FedNow',
      currency: 'USD',
      at: '2026-01-05T09:00:00Z',
    });
  });
});
