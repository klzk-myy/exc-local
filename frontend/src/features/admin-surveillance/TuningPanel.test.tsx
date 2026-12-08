/**
 * TuningPanel — version list render, DRAFT proposal submit, atomic
 * activate and the backtest read — via boundAdminApi + fetch-mocked
 * apiClient.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';

import { apiClient } from '@/app/runtime';
import { boundAdminApi } from '@/lib/env';
import { resetSessionForTests } from '@/lib/auth/session';
import { installFetchMock, renderApp, signInForTests } from '@/test/accountMocks';

import { TuningPanel } from './TuningPanel';

vi.mock('@/app/runtime', () => import('@/test/accountMocks').then((m) => m.runtimeModule()));

const ROUTES = {
  'GET /api/v1/admin/surveillance/tuning': {
    body: {
      tuning: [
        { signal_type: 'THIN_BOOK', version: 3, status: 'DRAFT', fp_target_pct: 0.5 },
        { signal_type: 'WASH_TRADE', version: 7, status: 'ACTIVE' },
      ],
    },
  },
  'GET /api/v1/admin/surveillance/tuning/THIN_BOOK/backtest': {
    body: { fp_rate: 0.31, samples: 1200 },
  },
  'POST /api/v1/admin/surveillance/tuning': { body: { version: 4 } },
  'POST /api/v1/admin/surveillance/tuning/THIN_BOOK/activate': { body: {} },
};

const adminApi = () => boundAdminApi(apiClient, 'dev');

function bodyOf(calls: { method: string; url: string; init?: RequestInit }[], frag: string) {
  const c = calls.find((x) => x.method !== 'GET' && x.url.includes(frag));
  expect(c, `no request for ${frag}`).toBeDefined();
  return JSON.parse(c?.init?.body as string) as unknown;
}

beforeEach(() => {
  resetSessionForTests();
  signInForTests({ roles: ['Risk Manager'] });
});

describe('TuningPanel', () => {
  it('renders versions; only non-ACTIVE rows offer Activate', async () => {
    installFetchMock(ROUTES);
    renderApp(<TuningPanel adminApi={adminApi()} />);

    expect(await screen.findByText(/THIN_BOOK v3 · DRAFT/)).toBeInTheDocument();
    expect(screen.getByText(/fp≤0\.5%/)).toBeInTheDocument();
    expect(screen.getByText(/WASH_TRADE v7 · ACTIVE/)).toBeInTheDocument();
    expect(screen.getAllByRole('button', { name: 'Backtest' })).toHaveLength(2);
    expect(screen.getAllByRole('button', { name: 'Activate' })).toHaveLength(1);
  });

  it('shows the empty-state row when no versions exist', async () => {
    installFetchMock({ 'GET /api/v1/admin/surveillance/tuning': { body: { tuning: [] } } });
    renderApp(<TuningPanel adminApi={adminApi()} />);
    expect(await screen.findByText('No tuning versions.')).toBeInTheDocument();
  });

  it('propose posts parsed JSON params and confirms the DRAFT', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<TuningPanel adminApi={adminApi()} />);

    await screen.findByText(/THIN_BOOK/);
    await user.type(screen.getByLabelText('Signal type'), 'SPOOFING');
    await user.clear(screen.getByLabelText('Params (JSON)'));
    await user.click(screen.getByLabelText('Params (JSON)'));
    await user.paste('{"depth":3}');
    await user.type(screen.getByLabelText('FP target %'), '0.4');
    await user.click(screen.getByRole('button', { name: 'Propose DRAFT' }));

    expect(await screen.findByText('Tuning proposal recorded as DRAFT')).toBeInTheDocument();
    expect(bodyOf(calls, '/admin/surveillance/tuning')).toEqual({
      signal_type: 'SPOOFING',
      params: { depth: 3 },
      fp_target_pct: 0.4,
    });
  });

  it('activate posts the version and backtest renders the result', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<TuningPanel adminApi={adminApi()} />);

    await screen.findByText(/THIN_BOOK/);
    await user.click(screen.getByRole('button', { name: 'Activate' }));
    expect(await screen.findByText('THIN_BOOK v3 ACTIVE')).toBeInTheDocument();
    expect(bodyOf(calls, '/tuning/THIN_BOOK/activate')).toEqual({ version: 3 });

    await user.click(screen.getAllByRole('button', { name: 'Backtest' })[0]!);
    expect(calls.some((c) => c.url.includes('/tuning/THIN_BOOK/backtest'))).toBe(true);
    expect(await screen.findByLabelText('Backtest THIN_BOOK')).toHaveTextContent('0.31');
  });

  it('surfaces query failure via the alert region', async () => {
    installFetchMock({
      'GET /api/v1/admin/surveillance/tuning': {
        status: 500,
        body: { type: 'error', error: 'INTERNAL', message: 'tuning store down', status: 500 },
      },
    });
    renderApp(<TuningPanel adminApi={adminApi()} />);
    expect(await screen.findByRole('alert')).toHaveTextContent('tuning store down');
  });
});
