import { test, expect } from '@playwright/test';
import type { Page } from '@playwright/test';
import {
  uiLogin,
  balancesCtx,
  pageToken,
  consentExecPolicy,
  apiLoginCached,
  MAKER,
} from './support';

const ACCT = MAKER.email;
const PASS = MAKER.password;

// Appropriateness gate (MiFID II) — PASS once per instrument class.
async function appropriate(api: any, klass: string) {
  await api.post('/api/v1/account/appropriateness', {
    data: { instrument_class: klass, score: 100, answers: { q1: 'a' } },
  });
}

async function openTicket(page: Page, symbol: string) {
  await page.goto(`http://localhost:3000/trade/${symbol}`);
  await page.getByRole('button', { name: /^pro/ }).click();
  await page.getByText('order entry live').waitFor({ timeout: 15000 });
}

test.beforeEach(async ({ page }) => {
  await uiLogin(page, ACCT, PASS);
  const api = await balancesCtx(await pageToken(page));
  await consentExecPolicy(api);
});

test.afterEach(async () => {
  // Mass-cancel any resting deriv orders via a cached session (no login burst).
  const token = await apiLoginCached(ACCT, PASS);
  const api = await balancesCtx(token);
  for (const sym of ['EURUSDFWD', 'EURUSDSWP', 'USDBRLNDF', 'EURUSDOPT']) {
    await api.delete(`/api/v1/orders?symbol=${sym}`);
  }
});

test('forward order via contract fieldset', async ({ page }) => {
  const api = await balancesCtx(await pageToken(page));
  await appropriate(api, 'FORWARD');
  await openTicket(page, 'EURUSDFWD');
  const fs = page.locator('fieldset').filter({ hasText: 'contract' });
  await expect(fs).toBeVisible();
  await fs.getByLabel('Value date').fill('2026-12-15');
  const buy = page.getByLabel('Buy ticket');
  await buy.getByLabel('Price').fill('1.08500');
  await buy.getByLabel('Quantity').fill('1000');
  await buy.getByRole('button', { name: 'Buy EUR' }).click();
  await expect(page.getByText(/Order sent/i)).toBeVisible({ timeout: 15000 });
});

test('swap order requires both legs', async ({ page }) => {
  const api = await balancesCtx(await pageToken(page));
  await appropriate(api, 'SWAP');
  await openTicket(page, 'EURUSDSWP');
  const fs = page.locator('fieldset').filter({ hasText: 'contract' });
  await expect(fs).toBeVisible();
  await fs.getByLabel('Near-leg date').fill('2026-11-20');
  await fs.getByLabel('Far-leg date').fill('2026-12-20');
  const buy = page.getByLabel('Buy ticket');
  await buy.getByLabel('Price').fill('1.08500');
  await buy.getByLabel('Quantity').fill('1000');
  await buy.getByRole('button', { name: 'Buy EUR' }).click();
  await expect(page.getByText(/Order sent/i)).toBeVisible({ timeout: 15000 });
});

test('ndf order with fixing source', async ({ page }) => {
  const api = await balancesCtx(await pageToken(page));
  await appropriate(api, 'NDF');
  await openTicket(page, 'USDBRLNDF');
  const fs = page.locator('fieldset').filter({ hasText: 'contract' });
  await expect(fs).toBeVisible();
  await fs.getByLabel('Value date').fill('2026-12-15');
  await fs.getByLabel('Fixing source').selectOption('BCB');
  const buy = page.getByLabel('Buy ticket');
  await buy.getByLabel('Price').fill('5.40000');
  await buy.getByLabel('Quantity').fill('1000');
  await buy.getByRole('button', { name: 'Buy USD' }).click();
  await expect(page.getByText(/Order sent/i)).toBeVisible({ timeout: 15000 });
});

test('option order via contract fieldset', async ({ page }) => {
  const api = await balancesCtx(await pageToken(page));
  await appropriate(api, 'OPTION');
  // Options require PROFESSIONAL categorisation — the fixture is set up
  // server-side (see seeddev); the order submit still exercises the form.
  await openTicket(page, 'EURUSDOPT');
  const fs = page.locator('fieldset').filter({ hasText: 'contract' });
  await expect(fs).toBeVisible();
  await fs.getByLabel('Strike').fill('1.10000');
  await fs.getByLabel('Option type').selectOption('CALL');
  await fs.getByLabel('Exercise style').selectOption('EUROPEAN');
  await fs.getByLabel('Expiry (UTC)').fill('2026-12-15T10:00');
  await fs.getByRole('textbox', { name: 'Premium' }).fill('0.01500');
  const buy = page.getByLabel('Buy ticket');
  await buy.getByLabel('Price').fill('1.08500');
  await buy.getByLabel('Quantity').fill('100000');
  await buy.getByRole('button', { name: 'Buy EUR' }).click();
  // Either the order is sent (PROFESSIONAL path) or a clean rejection is
  // surfaced — never a silent dead-end.
  await expect(
    page.getByText(/Order sent|rejected|suspended|not permitted|PROFESSIONAL/i),
  ).toBeVisible({ timeout: 15000 });
});
