import { expect, test } from '@playwright/test';

import { ORDERS, balancesCtx, pageToken, seedSession, watchErrors } from './support';

/**
 * Route-coverage sweep — the 26 paths sidebar.spec.ts and admin.spec.ts
 * do not reach: public auth/venue pages, authed pages without sidebar
 * entries, dynamic :symbol/:id routes, and the catch-all.
 *
 * Same contract as the sidebar sweep: no 404 fallback, URL sticks,
 * RouteTitle ran, zero console/page/response errors.
 */

const PUBLIC_PATHS = [
  '/register',
  '/forgot-password',
  '/reset-password',
  '/verify-email',
  // Transparency's public security/disclosure page — not the authed
  // settings SecurityPanel — so it sits in the public sweep.
  '/security',
  '/status',
  '/discovery',
  '/explorer',
  '/transparency',
  '/fee-tiers',
];

// Authed pages with no sidebar link (reached via other nav surfaces).
const AUTHED_PATHS = [
  '/orders',
  '/notifications',
  '/analytics',
  '/backtest',
  '/copy-grid',
  '/performance',
  '/reports',
  '/account/sessions',
];

// Dynamic routes resolved against the seeded EUR/USD book.
const SYMBOL_PATHS = ['/chart/EURUSD', '/book/EURUSD', '/depth/EURUSD'];

// Optional-param routes render their empty-selection state at the bare path.
const OPTIONAL_PARAM_PATHS = ['/calculator', '/advanced'];

test.describe('public routes', () => {
  test('all public paths render without errors', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    for (const path of PUBLIC_PATHS) {
      await page.goto(path);

      const notFound = page.getByText('Page not found', { exact: false });
      await expect(notFound, `${path} hit 404`).toHaveCount(0);
      await expect(page).toHaveURL(new RegExp(`${escapeRegex(path)}$`));
      await expect(page).toHaveTitle(/.+ — Exchange/);
      expect(
        consoleErrors,
        `${path} produced console errors:\n${consoleErrors.join('\n')}`,
      ).toHaveLength(0);
    }
  });

  test('unauthenticated guard redirects authed paths to login', async ({ page }) => {
    // /analytics is intentionally session-free — it renders public-tier
    // market analytics with honest INSUFFICIENT_COHORT panels rather
    // than bouncing to login, so it is not in this list.
    for (const path of ['/orders', '/account/sessions']) {
      await page.goto(path);
      await expect(page, `${path} did not redirect to login`).toHaveURL(/\/login/);
    }
  });
});

test.describe('authed routes', () => {
  test.beforeEach(async ({ page }) => {
    // Injected session — render sweeps share one cached login instead of
    // spending a §8.8 session slot per test (5/account, evicts oldest).
    await seedSession(page, ORDERS.email, ORDERS.password);
  });

  test('all authed paths render without errors', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    for (const path of AUTHED_PATHS) {
      await page.goto(path);

      const notFound = page.getByText('Page not found', { exact: false });
      await expect(notFound, `${path} hit 404`).toHaveCount(0);
      await expect(page).toHaveURL(new RegExp(`${escapeRegex(path)}$`));
      await expect(page).toHaveTitle(/.+ — Exchange/);
      expect(
        consoleErrors,
        `${path} produced console errors:\n${consoleErrors.join('\n')}`,
      ).toHaveLength(0);
    }
  });

  test('dynamic symbol routes render without errors', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    for (const path of SYMBOL_PATHS) {
      await page.goto(path);

      const notFound = page.getByText('Page not found', { exact: false });
      await expect(notFound, `${path} hit 404`).toHaveCount(0);
      await expect(page).toHaveURL(new RegExp(`${escapeRegex(path)}$`));
      await expect(page).toHaveTitle(/.+ — Exchange/);
      expect(
        consoleErrors,
        `${path} produced console errors:\n${consoleErrors.join('\n')}`,
      ).toHaveLength(0);
    }
  });

  test('optional-param routes render their base state', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    for (const path of OPTIONAL_PARAM_PATHS) {
      await page.goto(path);

      const notFound = page.getByText('Page not found', { exact: false });
      await expect(notFound, `${path} hit 404`).toHaveCount(0);
      await expect(page).toHaveTitle(/.+ — Exchange/);
      expect(
        consoleErrors,
        `${path} produced console errors:\n${consoleErrors.join('\n')}`,
      ).toHaveLength(0);
    }
  });

  test('ticket detail route renders for a real ticket', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    // Reuse an existing ticket when the account has one — the create
    // endpoint's account-keyed rate bucket is tight, and a second ticket
    // per run adds nothing. The goto() first puts the page on-origin so
    // pageToken can read the injected session (sessionStorage is
    // inaccessible on about:blank).
    await page.goto('/support');
    const api = await balancesCtx(await pageToken(page));
    const list = await api.get('/api/v1/support/tickets?limit=1');
    expect(list.ok(), `ticket list ${list.status()}`).toBeTruthy();
    const { data: tickets } = (await list.json()) as { data: { ticket_id: number }[] };
    let id = tickets[0]?.ticket_id;
    if (id === undefined) {
      const create = await api.post('/api/v1/support/tickets', {
        data: {
          category: 'TECHNICAL',
          subject: 'route coverage seed',
          body: 'created by the e2e route sweep',
        },
      });
      expect(create.ok(), `ticket create ${create.status()}`).toBeTruthy();
      id = ((await create.json()) as { ticket_id: number }).ticket_id;
    }
    const href = `/support/tickets/${id}`;
    await page.goto(href);

    const notFound = page.getByText('Page not found', { exact: false });
    await expect(notFound, `${href} hit 404`).toHaveCount(0);
    await expect(page).toHaveTitle(/.+ — Exchange/);
    expect(consoleErrors, `${href} produced console errors`).toHaveLength(0);
  });

  test('logout ends the session and lands on login', async ({ page }) => {
    await page.goto('/logout');
    await expect(page).toHaveURL(/\/login/);

    // The session is gone — a guarded path bounces back to login too.
    await page.goto('/orders');
    await expect(page).toHaveURL(/\/login/);
  });

  test('catch-all renders the Not found page', async ({ page }) => {
    await page.goto('/definitely-not-a-real-route');
    await expect(page.getByText('Page not found', { exact: false })).toBeVisible();
    await expect(page).toHaveTitle(/.+ — Exchange/);
  });
});

function escapeRegex(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}
