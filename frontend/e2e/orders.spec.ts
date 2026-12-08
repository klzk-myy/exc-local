import { expect, test, type APIRequestContext } from '@playwright/test';

import {
  ORDERS,
  SYMBOL,
  SYMBOL_URL,
  balancesCtx,
  consentExecPolicy,
  massCancelCtx,
  pageToken,
  uiLogin,
} from './support';

/**
 * Order-lifecycle UI path: place a *resting* LIMIT bid far below market
 * via the ticket, then cancel it through the Blotter's Open orders tab —
 * the cancel button, confirm modal, list removal, and status transition
 * are all exercised (teardown previously only used the REST mass-cancel).
 *
 * The bid rests at 1.06000 — below the ~1.10 book so it never crosses,
 * but inside the instrument's PRICE_BAND (−5% floor on EUR/USD, so a
 * 0.90 bid would be rejected PRICE_OUT_OF_BAND). Note `balances.locked`
 * is the *settlement* leg only — resting-order margin is a separate
 * reservation system — so the status assertions run on the orders list:
 * ACTIVE after submit, CANCELLED after the UI cancel.
 *
 * Session hygiene: everything runs under the UI login's own token —
 * cleanup included — so the spec spends exactly one §8.8 session slot.
 * A leftover bid is harmless (off-market but inside the band) and is
 * cleared at the start of the next run by the same sweep.
 */
test.describe('order lifecycle', () => {
  test.setTimeout(60_000);

  /** Status of the order at `price` on SYMBOL via the same REST list the
   * Blotter reads — undefined while the row isn't visible yet OR the
   * shared edge rate bucket 429s (poll retries through the window). */
  async function orderStatus(
    api: APIRequestContext,
    price: string,
  ): Promise<string | undefined> {
    const res = await api.get(`/api/v1/orders?symbol=${encodeURIComponent(SYMBOL)}&limit=50`);
    if (!res.ok()) return undefined;
    const body = (await res.json()) as {
      data: { price?: string; status: string }[];
    };
    const want = Number(price);
    // List is order_seq-desc — the first price match is the newest order,
    // so stale CANCELLED rows at the same price can't shadow a live one.
    return body.data.find((o) => o.price !== undefined && Number(o.price) === want)?.status;
  }

  test('resting limit → blotter cancel → confirm → status CANCELLED', async ({ page }) => {
    await uiLogin(page, ORDERS.email, ORDERS.password);
    const api = await balancesCtx(await pageToken(page));
    // Clean slate + consent gate via the page session — no extra login
    // burns a §8.8 cap slot.
    await massCancelCtx(api);
    await consentExecPolicy(api);

    await page.goto(SYMBOL_URL);
    await page.getByRole('button', { name: /^pro/ }).click();
    const entry = page.getByLabel('Advanced order entry');
    await expect(page.getByText('order entry live')).toBeVisible({ timeout: 15_000 });

    // Resting LIMIT buy — 1.06000 sits below the ~1.10 market (never
    // crosses) but inside the −5% PRICE_BAND floor.
    await entry.getByLabel('Order type').selectOption('LIMIT');
    const buy = entry.getByLabel('Buy ticket');
    await buy.getByLabel('Price').fill('1.06000');
    await buy.getByLabel('Quantity').fill('1000');
    await buy.getByRole('button', { name: 'Buy EUR' }).click();
    await expect(page.getByText(/Order sent/i)).toBeVisible({ timeout: 15_000 });

    // The order is live on the engine (ACTIVE), not just acknowledged.
    await expect
      .poll(() => orderStatus(api, '1.06'), { timeout: 20_000, intervals: [1_000, 2_000, 4_000] })
      .toBe('ACTIVE');

    // The Blotter → Open orders tab lists the order with a Cancel action.
    await page.getByRole('tab', { name: 'Open orders' }).click();
    const row = page
      .getByRole('row')
      .filter({ hasText: 'EUR/USD' })
      .filter({ hasText: 'BUY' })
      .filter({ hasText: '1.06' })
      .first();
    await expect(row).toBeVisible();
    await row.getByRole('button', { name: 'Cancel' }).click();

    // Confirm modal — the destructive action is explicit, not one-click.
    await page
      .getByRole('dialog')
      .getByRole('button', { name: 'Cancel order', exact: true })
      .click();

    // Row leaves the open-orders list…
    await expect(row).toHaveCount(0, { timeout: 10_000 });
    // …and the engine confirms the terminal state.
    await expect
      .poll(() => orderStatus(api, '1.06'), { timeout: 20_000, intervals: [1_000, 2_000, 4_000] })
      .toBe('CANCELLED');
  });
});
