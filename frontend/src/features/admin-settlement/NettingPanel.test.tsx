/**
 * NettingPanel — batch list/expand, run-cycle form, batch verbs
 * (dispatch/settle/bust), rail evaluation and instruction roll, all
 * driven through the real boundAdminApi over a fetch-mocked apiClient.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';

import { apiClient } from '@/app/runtime';
import { boundAdminApi } from '@/lib/env';
import { resetSessionForTests } from '@/lib/auth/session';
import { installFetchMock, renderApp, signInForTests } from '@/test/accountMocks';

import { NettingPanel } from './NettingPanel';

vi.mock('@/app/runtime', () => import('@/test/accountMocks').then((m) => m.runtimeModule()));

const ROUTES = {
  'GET /api/v1/admin/settlement/netting/batches': {
    body: {
      batches: [
        {
          id: 5,
          counterparty_account_id: 9,
          currency: 'USD',
          value_date: '2026-01-05',
          status: 'OPEN',
          line_count: 2,
        },
      ],
    },
  },
  'GET /api/v1/admin/settlement/netting/batches/5/lines': {
    body: { lines: [{ id: 1, amount: '100' }] },
  },
  'GET /api/v1/admin/settlement/rail-schedules': {
    body: { schedules: [{ rail: 'SWIFT', cutoff: '16:00' }] },
  },
  'POST /api/v1/admin/settlement/netting/run': { body: { batch_id: 6 } },
  'POST /api/v1/admin/settlement/netting/batches/5/dispatch': { body: {} },
  'POST /api/v1/admin/settlement/netting/batches/5/settle': { body: {} },
  'POST /api/v1/admin/settlement/netting/batches/5/bust': { body: {} },
  'POST /api/v1/admin/settlement/rail-schedules/evaluate': { body: { open: false } },
  'POST /api/v1/admin/settlement/instructions/7/roll': { body: {} },
};

const adminApi = () => boundAdminApi(apiClient, 'dev');

/** Parse the JSON body of the last non-GET call matching a path fragment. */
function bodyOf(calls: { method: string; url: string; init?: RequestInit }[], frag: string) {
  const c = calls.find((x) => x.method !== 'GET' && x.url.includes(frag));
  expect(c, `no request for ${frag}`).toBeDefined();
  return JSON.parse(c?.init?.body as string) as unknown;
}

beforeEach(() => {
  resetSessionForTests();
  signInForTests({ roles: ['Finance Ops'] });
});

describe('NettingPanel', () => {
  it('renders batches + schedules and expands a batch to fetch its lines', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<NettingPanel adminApi={adminApi()} />);

    expect(await screen.findByText('#5 cp 9 · USD · 2026-01-05')).toBeInTheDocument();
    expect(screen.getByText(/"rail":"SWIFT"/)).toBeInTheDocument();

    await user.click(screen.getByRole('button', { name: /#5 cp 9/ }));
    expect(await screen.findByText(/"amount":"100"/)).toBeInTheDocument();
    expect(calls.some((c) => c.url.includes('/netting/batches/5/lines'))).toBe(true);
  });

  it('runs a netting cycle with the entered parameters', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<NettingPanel adminApi={adminApi()} />);

    await user.type(screen.getByLabelText('Counterparty account id'), '9');
    // 'Currency' also labels the rail-eval input — the run form is first in
    // DOM order.
    const currency = screen.getAllByLabelText('Currency')[0]!;
    await user.clear(currency);
    await user.type(currency, 'EUR');
    await user.type(screen.getByLabelText('Value date'), '2026-01-05');
    await user.click(screen.getByRole('button', { name: 'Run netting cycle' }));

    expect(await screen.findByText('Netting cycle executed')).toBeInTheDocument();
    expect(bodyOf(calls, '/netting/run')).toEqual({
      counterparty_account_id: 9,
      currency: 'EUR',
      value_date: '2026-01-05',
    });
  });

  it('dispatches and busts batches with the verb form', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<NettingPanel adminApi={adminApi()} />);

    await user.type(screen.getByLabelText('Batch id'), '5');
    await user.click(screen.getByRole('button', { name: 'Dispatch' }));
    expect(await screen.findByText('Batch #5 dispatch applied')).toBeInTheDocument();
    expect(bodyOf(calls, '/batches/5/dispatch')).toEqual({ rail: 'SWIFT' });

    // Bust requires a reason and parses the csv instruction list.
    expect(screen.getByRole('button', { name: 'Bust' })).toBeDisabled();
    await user.type(screen.getByLabelText('Instruction ids (bust, csv)'), '11, x, 12');
    await user.type(screen.getByLabelText('Reason (bust)'), 'bad fill');
    await user.click(screen.getByRole('button', { name: 'Bust' }));
    expect(await screen.findByText('Batch #5 bust applied')).toBeInTheDocument();
    expect(bodyOf(calls, '/batches/5/bust')).toEqual({
      instruction_ids: [11, 12],
      reason: 'bad fill',
    });
  });

  it('evaluates a rail cut-off and rolls an instruction', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<NettingPanel adminApi={adminApi()} />);

    await user.click(screen.getByRole('button', { name: 'Evaluate' }));
    expect(bodyOf(calls, '/rail-schedules/evaluate')).toEqual({
      rail: 'SWIFT',
      currency: 'USD',
      at: undefined,
    });
    expect(await screen.findByText(/Rail evaluation/)).toBeInTheDocument();

    await user.type(screen.getByLabelText('Roll settlement instruction id'), '7');
    await user.click(screen.getByRole('button', { name: 'Roll to next value date' }));
    expect(await screen.findByText('Instruction #7 rolled to next value date')).toBeInTheDocument();
    expect(calls.some((c) => c.url.includes('/instructions/7/roll'))).toBe(true);
  });

  it('surfaces query and mutation failures instead of swallowing them', async () => {
    const user = userEvent.setup();
    installFetchMock({
      'GET /api/v1/admin/settlement/netting/batches': {
        status: 500,
        body: { type: 'error', error: 'INTERNAL', message: 'batches down', status: 500 },
      },
      'GET /api/v1/admin/settlement/rail-schedules': { body: { schedules: [] } },
      'POST /api/v1/admin/settlement/netting/run': {
        status: 500,
        body: { type: 'error', error: 'INTERNAL', message: 'run failed', status: 500 },
      },
    });
    renderApp(<NettingPanel adminApi={adminApi()} />);

    expect(await screen.findByRole('alert')).toHaveTextContent('batches down');
    await user.type(screen.getByLabelText('Counterparty account id'), '9');
    await user.type(screen.getByLabelText('Value date'), '2026-01-05');
    await user.click(screen.getByRole('button', { name: 'Run netting cycle' }));
    expect(await screen.findByText('run failed')).toBeInTheDocument();
  });
});
