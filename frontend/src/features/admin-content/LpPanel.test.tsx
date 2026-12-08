/**
 * LpPanel — LP id gating, detail + instrument table render, alert trail
 * with the open-only toggle, the guarded update form, and the access-
 * denied branch. All requests ride boundAdminApi over a fetch-mocked
 * apiClient.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';

import { apiClient } from '@/app/runtime';
import { boundAdminApi } from '@/lib/env';
import { resetSessionForTests } from '@/lib/auth/session';
import { installFetchMock, renderApp, signInForTests } from '@/test/accountMocks';

import { LpPanel } from './LpPanel';

vi.mock('@/app/runtime', () => import('@/test/accountMocks').then((m) => m.runtimeModule()));

const DETAIL = {
  lp_id: 3,
  name: 'FlowBank LP',
  status: 'ACTIVE',
  connection_type: 'FIX',
  fix_session_enabled: true,
  staleness_timeout_ms: 2500,
  instruments: [
    {
      instrument_id: 11,
      symbol: 'EURUSD',
      enabled: true,
      spread_markup_bid_bps: '0.4',
      spread_markup_ask_bps: '0.5',
      skew_bps: '0.0',
      staleness_timeout_ms: 2500,
    },
    { instrument_id: 12, symbol: '', enabled: false },
  ],
};

const OPEN_ALERT = {
  id: 90,
  lp_id: 3,
  metric: 'REJECT_RATIO',
  observed: 8,
  threshold: 5,
  window: '1h',
  status: 'OPEN',
  emitted_at: '2026-01-04T12:00:00Z',
};
const CLOSED_ALERT = {
  id: 91,
  lp_id: 3,
  metric: 'STALE_TICKS',
  status: 'CLOSED',
  emitted_at: '2026-01-03',
};

const ROUTES = {
  'GET /api/v1/admin/liquidity-providers/3': { body: DETAIL },
  // Query strings are stripped from route keys — branch on `open` in a
  // handler so open-only vs full-trail both resolve.
  'GET /api/v1/admin/liquidity-providers/3/alerts': {
    handler: (url: string) => ({
      body: {
        alerts:
          new URL(url, 'http://test.local').searchParams.get('open') === '1'
            ? [OPEN_ALERT]
            : [OPEN_ALERT, CLOSED_ALERT],
      },
    }),
  },
};

const adminApi = () => boundAdminApi(apiClient, 'dev');

beforeEach(() => {
  resetSessionForTests();
  signInForTests({ roles: ['Risk Manager'] });
});

describe('LpPanel', () => {
  it('keeps queries disabled until a positive LP id is entered', () => {
    const calls = installFetchMock(ROUTES);
    renderApp(<LpPanel adminApi={adminApi()} />);
    expect(calls).toHaveLength(0);
    expect(screen.queryByText('FlowBank LP')).not.toBeInTheDocument();
  });

  it('renders detail and open alerts once the id is entered', async () => {
    installFetchMock(ROUTES);
    renderApp(<LpPanel adminApi={adminApi()} />);

    await userEvent.type(screen.getByLabelText('LP id'), '3');
    expect(await screen.findByText('FlowBank LP')).toBeInTheDocument();
    // Detail strip + instrument table.
    expect(screen.getByText('EURUSD')).toBeInTheDocument();
    expect(screen.getByText('#12')).toBeInTheDocument(); // symbol-less fallback
    expect(screen.getByText('0.4 / 0.5')).toBeInTheDocument();
    // Open alerts only by default.
    expect(await screen.findByText('REJECT_RATIO')).toBeInTheDocument();
    expect(screen.queryByText('STALE_TICKS')).not.toBeInTheDocument();
  });

  it('refetches the full alert trail when the open-only box is unchecked', async () => {
    const calls = installFetchMock(ROUTES);
    renderApp(<LpPanel adminApi={adminApi()} />);

    await userEvent.type(screen.getByLabelText('LP id'), '3');
    await screen.findByText('REJECT_RATIO');
    await userEvent.click(screen.getByLabelText('Open alerts only'));

    expect(await screen.findByText('STALE_TICKS')).toBeInTheDocument();
    expect(
      calls.some((c) => c.method === 'GET' && c.url.endsWith('/liquidity-providers/3/alerts')),
    ).toBe(true);
  });

  it('submits the guarded update with status, staleness and reason', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock({
      ...ROUTES,
      'PUT /api/v1/admin/liquidity-providers/3': { body: {} },
    });
    renderApp(<LpPanel adminApi={adminApi()} />);

    await user.type(screen.getByLabelText('LP id'), '3');
    await screen.findByText('FlowBank LP');

    // Reason gates the button.
    const btn = screen.getByRole('button', { name: 'Update LP' });
    expect(btn).toBeDisabled();
    await user.type(screen.getByLabelText('staleness_timeout_ms'), '5000');
    await user.type(screen.getByLabelText('Update reason'), 'spread regression');
    expect(btn).toBeEnabled();
    await user.click(btn);

    expect(
      await screen.findByText('LP #3 updated — guarded lifecycle enforced server-side.'),
    ).toBeInTheDocument();
    const put = calls.find((c) => c.method === 'PUT');
    expect(put?.url).toContain('/admin/liquidity-providers/3');
    expect(JSON.parse(put?.init?.body as string)).toEqual({
      status: 'SUSPENDED',
      staleness_timeout_ms: 5000,
      reason: 'spread regression',
    });
  });

  it('renders the access-denied card on a 403 detail failure', async () => {
    installFetchMock({
      ...ROUTES,
      'GET /api/v1/admin/liquidity-providers/3': {
        status: 403,
        body: { type: 'error', error: 'FORBIDDEN', message: 'no role', status: 403 },
      },
    });
    renderApp(<LpPanel adminApi={adminApi()} />);

    await userEvent.type(screen.getByLabelText('LP id'), '3');
    expect(
      await screen.findByText('LP management requires a Risk Manager role.'),
    ).toBeInTheDocument();
  });
});
