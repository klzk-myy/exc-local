/**
 * DoraPanel — governance pack table, generate/release mutations
 * (4-eyes gating), residency/ICT query render, and error surfaces.
 * Requests ride the real boundAdminApi over a fetch-mocked apiClient.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { screen } from '@testing-library/react';
import userEvent from '@testing-library/user-event';

import { apiClient } from '@/app/runtime';
import { boundAdminApi } from '@/lib/env';
import { resetSessionForTests } from '@/lib/auth/session';
import { installFetchMock, renderApp, signInForTests } from '@/test/accountMocks';

import { DoraPanel } from './DoraPanel';

vi.mock('@/app/runtime', () => import('@/test/accountMocks').then((m) => m.runtimeModule()));

const ROUTES = {
  'GET /api/v1/admin/governance-packs': {
    body: {
      governance_packs: [
        {
          pack_id: 7,
          kind: 'CEO_DAILY',
          period: '2026-01-04',
          status: 'GENERATED',
          content_hash: 'abcdef0123456789',
          generated_at: '2026-01-04T08:00:00Z',
          released_at: null,
        },
      ],
    },
  },
  'GET /api/v1/admin/data-residency/policies': {
    body: {
      policies: [
        {
          jurisdiction_code: 'EU',
          home_region: 'eu-west-1',
          kms_key_id: 'kms-eu',
          s3_bucket: 'exc-eu',
          adequate: true,
          transfer_instrument: 'ADEQUACY',
        },
      ],
    },
  },
  'GET /api/v1/admin/data-residency/access-log': { body: { access_log: [] } },
  'GET /api/v1/admin/ict-providers': {
    body: {
      ict_providers: [
        {
          id: 5,
          name: 'AWS',
          ict_service: 'cloud hosting',
          concentration: 'HIGH',
          status: 'ACTIVE',
          next_review_at: '2026-06-01T00:00:00Z',
        },
        {
          id: 9,
          name: 'OldVendor',
          ict_service: 'colocation',
          concentration: 'LOW',
          status: 'RETIRED',
        },
      ],
    },
  },
  'GET /api/v1/admin/ict-providers/due': {
    body: {
      alerts: [
        {
          code: 'REVIEW_OVERDUE',
          provider_id: 5,
          name: 'AWS',
          summary: 'annual review overdue',
          due_at: '2026-01-01T00:00:00Z',
        },
      ],
    },
  },
  'POST /api/v1/admin/recert': { body: { campaign: { id: 44 } } },
  'GET /api/v1/admin/recert/44': {
    body: { campaign: { id: 44, label: 'q1-attestation' }, bindings: [] },
  },
  'POST /api/v1/admin/recert/44/decisions': { body: {} },
  'POST /api/v1/admin/ict-providers': { body: {} },
  'PUT /api/v1/admin/ict-providers/5': { body: {} },
  'DELETE /api/v1/admin/ict-providers/5': { body: {} },
  'POST /api/v1/admin/ict-providers/5/reviews': { body: {} },
};

const adminApi = () => boundAdminApi(apiClient, 'dev');

beforeEach(() => {
  resetSessionForTests();
  signInForTests({ roles: ['Risk Manager'] });
});

describe('DoraPanel', () => {
  it('renders the governance pack table and residency policy', async () => {
    installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);

    // 'CEO_DAILY' also labels the kind <option> — await the pack-table-only
    // cell (hash prefix) before asserting.
    expect(await screen.findByText(/abcdef012345/)).toBeInTheDocument();
    expect(await screen.findByText('EU')).toBeInTheDocument();
  });

  it('generates a pack with the selected kind and label', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText(/abcdef012345/);

    await user.type(screen.getByLabelText('Pack label'), '2026-01-05');
    await user.click(screen.getByRole('button', { name: 'Generate' }));
    const gen = calls.find((c) => c.url.includes('/admin/governance-packs/generate'));
    expect(gen).toBeDefined();
    expect(JSON.parse(gen?.init?.body as string)).toEqual({
      kind: 'CEO_DAILY',
      label: '2026-01-05',
    });
    expect((gen?.init?.headers as Record<string, string>)['X-Admin-Env']).toBe('dev');
  });

  it('gates release on pack+approver ids (4-eyes)', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText(/abcdef012345/);

    const btn = screen.getByRole('button', { name: 'Release (4-eyes)' });
    expect(btn).toBeDisabled();
    await user.type(screen.getByLabelText('Release pack id'), '7');
    await user.type(screen.getByLabelText('Release approver'), '42');
    await user.type(screen.getByLabelText('Release reason'), 'board approved');
    expect(btn).toBeEnabled();
    await user.click(btn);
    const rel = calls.find((c) => c.url.includes('/governance-packs/7/release'));
    expect(rel).toBeDefined();
    expect(JSON.parse(rel?.init?.body as string)).toEqual({
      approver_id: 42,
      reason: 'board approved',
    });
  });

  it('surfaces query failures in the pack section', async () => {
    installFetchMock({
      ...ROUTES,
      'GET /api/v1/admin/governance-packs': {
        status: 500,
        body: { type: 'error', error: 'INTERNAL', message: 'packs down', status: 500 },
      },
    });
    renderApp(<DoraPanel adminApi={adminApi()} />);
    expect(await screen.findByText('packs down')).toBeInTheDocument();
  });

  it('renders ICT providers, due alerts and retires a live provider', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);

    // Provider table + overdue-review alert banner.
    expect(await screen.findByText('AWS')).toBeInTheDocument();
    expect(screen.getByText('cloud hosting')).toBeInTheDocument();
    expect(screen.getByText(/annual review overdue/)).toBeInTheDocument();

    // Only the ACTIVE provider gets a Retire control.
    const retireBtns = screen.getAllByRole('button', { name: 'Retire' });
    expect(retireBtns).toHaveLength(1);
    await user.click(retireBtns[0]!);
    expect(await screen.findByText(/retired — record retained/)).toBeInTheDocument();
    expect(calls.some((c) => c.method === 'DELETE' && c.url.includes('/ict-providers/5'))).toBe(
      true,
    );
  });

  it('registers a new ICT provider when the id field is blank', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText('AWS');

    const form = screen.getByRole('form', { name: 'ICT provider upsert' });
    await user.type(screen.getByLabelText('ICT name'), 'OVH');
    await user.type(screen.getByLabelText('ICT service'), 'bare metal');
    await user.selectOptions(screen.getByLabelText('ICT concentration'), 'MEDIUM');
    const submit = form.querySelector('button[type=submit]')!;
    await user.click(submit);

    expect(await screen.findByText('ICT provider registered.')).toBeInTheDocument();
    const post = calls.find((c) => c.method === 'POST' && c.url.endsWith('/admin/ict-providers'));
    expect(post).toBeDefined();
    expect(JSON.parse(post?.init?.body as string)).toEqual({
      name: 'OVH',
      ict_service: 'bare metal',
      concentration: 'MEDIUM',
    });
  });

  it('updates an existing ICT provider via PUT when an id is set', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText('AWS');

    await user.type(screen.getByLabelText('ICT id (blank = create)'), '5');
    await user.type(screen.getByLabelText('ICT name'), 'AWS');
    await user.type(screen.getByLabelText('ICT service'), 'cloud hosting');
    await user.type(screen.getByLabelText('ICT owner'), 'risk-team');
    const form = screen.getByRole('form', { name: 'ICT provider upsert' });
    await user.click(form.querySelector('button[type=submit]')!);

    expect(await screen.findByText('ICT provider #5 updated.')).toBeInTheDocument();
    const put = calls.find((c) => c.method === 'PUT' && c.url.includes('/ict-providers/5'));
    expect(JSON.parse(put?.init?.body as string)).toEqual({
      name: 'AWS',
      ict_service: 'cloud hosting',
      concentration: 'LOW',
      owner: 'risk-team',
    });
  });

  it('opens a recert campaign and loads its report', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText('AWS');

    await user.type(screen.getByLabelText('Campaign label'), 'q1-attestation');
    await user.type(screen.getByLabelText('Campaign ends at'), '2026-03-31');
    await user.click(screen.getByRole('button', { name: 'Open campaign' }));
    expect(await screen.findByText(/Recertification campaign #44 opened/)).toBeInTheDocument();
    const open = calls.find((c) => c.method === 'POST' && c.url.endsWith('/admin/recert'));
    expect(JSON.parse(open?.init?.body as string)).toEqual({
      label: 'q1-attestation',
      ends_at: '2026-03-31',
    });

    await user.type(screen.getByLabelText('Report campaign id'), '44');
    await user.click(screen.getByRole('button', { name: 'Load report' }));
    // The report renders as JSON in a <pre>.
    expect(await screen.findByText(/q1-attestation/, { selector: 'pre' })).toBeInTheDocument();
  });

  it('records a recert decision on a binding', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText('AWS');

    await user.type(screen.getByLabelText('Decision campaign id'), '44');
    await user.type(screen.getByLabelText('Decision binding id'), '12');
    await user.selectOptions(screen.getByLabelText('Decision approve'), 'false');
    await user.type(screen.getByLabelText('Decision note'), 'stale access');
    const form = screen.getByRole('form', { name: 'Recert decision' });
    await user.click(form.querySelector('button[type=submit]')!);

    expect(await screen.findByText(/decision recorded on binding 12/)).toBeInTheDocument();
    const decide = calls.find((c) => c.url.includes('/recert/44/decisions'));
    expect(JSON.parse(decide?.init?.body as string)).toEqual({
      binding_id: 12,
      approve: false,
      note: 'stale access',
    });
  });

  it('records an ICT review event', async () => {
    const user = userEvent.setup();
    const calls = installFetchMock(ROUTES);
    renderApp(<DoraPanel adminApi={adminApi()} />);
    await screen.findByText('AWS');

    await user.type(screen.getByLabelText('Review provider id'), '5');
    await user.selectOptions(screen.getByLabelText('Review kind'), 'RENEWAL');
    const outcomeInput = screen.getByLabelText('Review outcome');
    await user.clear(outcomeInput);
    await user.type(outcomeInput, 'renewed-2y');
    await user.type(screen.getByLabelText('Review evidence ref'), 'doc://ev/9');
    const form = screen.getByRole('form', { name: 'ICT review event' });
    await user.click(form.querySelector('button[type=submit]')!);

    expect(await screen.findByText(/Provider review recorded \(#5\)/)).toBeInTheDocument();
    const rev = calls.find((c) => c.url.includes('/ict-providers/5/reviews'));
    expect(JSON.parse(rev?.init?.body as string)).toEqual({
      kind: 'RENEWAL',
      outcome: 'renewed-2y',
      evidence_ref: 'doc://ev/9',
    });
  });
});
