import { expect, request, test, type Page } from '@playwright/test';

import {
  API,
  HARNESS_XFF,
  MAKER,
  SYMBOL,
  SYMBOL_URL,
  TAKER,
  apiBalance,
  apiLoginCached,
  balancesCtx,
  consentExecPolicy,
  massCancel,
  pageToken,
  pollApiBalance,
  uiLogin,
  type Wallet,
} from './support';

/**
 * Wave-2 acceptance smoke path (Task 10.3.1): login → subscribe → place
 * order → close position, exercised end-to-end against the real stack
 * (vite dev proxy → gateway :8080 → matching_engine shard 0 via shm IPC,
 * PostgreSQL, Redis, NATS) with the settlement FillConsumer wired to the
 * gateway's sole out-ring reader (frame tap → settlement.FuncSource).
 *
 * Product semantics: EUR/USD is a deliverable SPOT pair and the seeded
 * accounts carry settlement_intent=PHYSICAL_DELIVERY, so a fill does NOT
 * mint a `positions` row — it segregates each side's deliverable
 * (available→locked, GL 2010→2011_PENDING_SETTLEMENT_DELIVERY) ahead of
 * T+2 rail settlement. "Close position" therefore means the offsetting
 * trade: after the round trip the taker holds both legs segregated
 * pending delivery, which the test asserts on the Balances table.
 *
 * Fixture contract (bring-up: register both users via the API, then
 * `services/bin/seeddev -reset` funds through real DEPOSIT journals and
 * sets kyc T1 + PHYSICAL_DELIVERY):
 *   taker e2e.taker@example.com / maker e2e.maker@example.com,
 *   password E2e-passphrase-9.
 * beforeEach re-seeds the book through the real order API so the spec is
 * deterministic against a live (WAL-recovered) engine book.
 */

async function seedBook(): Promise<void> {
  // Clear the TAKER's resting orders on this symbol too — a stale taker bid
  // above the seed bid makes the sell leg self-match and STP cancels the
  // incoming order (observed: order cancelled ~1ms after accept, 0 fills).
  await massCancel(TAKER.email, TAKER.password);
  await massCancel(MAKER.email, MAKER.password);

  const token = await apiLoginCached(MAKER.email, MAKER.password);
  const ctx = await request.newContext({
    baseURL: API,
    extraHTTPHeaders: { Authorization: `Bearer ${token}`, ...HARNESS_XFF },
  });
  for (const [side, price] of [
    ['BUY', '1.09990'],
    ['SELL', '1.10010'],
  ] as const) {
    // Order-submit shares the account-keyed rate bucket — bounded
    // backoff on 429 so suite-concurrent pressure doesn't flake setup.
    for (let attempt = 0; ; attempt++) {
      const res = await ctx.post('/api/v1/orders', {
        data: {
          symbol: SYMBOL,
          side,
          type: 'LIMIT',
          price,
          quantity: '1000',
          time_in_force: 'GTC',
        },
      });
      if (res.ok()) break;
      if (res.status() === 429 && attempt < 4) {
        await new Promise((r) => setTimeout(r, 1000 * 2 ** attempt));
        continue;
      }
      expect(res.ok(), `seed ${side} ${res.status()}: ${await res.text()}`).toBeTruthy();
    }
  }
  // Confirm both seeds actually rest on the book before the UI phase —
  // under parallel load an earlier cancel/fill leg can still be draining
  // when the page subscribes, and a 15s label timeout can't fix a level
  // that was never live.
  await expect
    .poll(
      async () => {
        const res = await ctx.get(`/api/v1/orders?symbol=${encodeURIComponent(SYMBOL)}&limit=20`);
        if (!res.ok()) return false;
        const { data } = (await res.json()) as { data: { price?: string; status: string }[] };
        const live = new Set(
          data
            .filter((o) => o.status === 'ACTIVE' && o.price !== undefined)
            .map((o) => Number(o.price)),
        );
        return live.has(1.0999) && live.has(1.1001);
      },
      { timeout: 20_000, intervals: [500, 1_000, 2_000] },
    )
    .toBe(true);
  await ctx.dispose();
}

/** Read a Balances row's Free/Used cells as numbers ("1,100.10" → 1100.10).
 * Throws after ~4s if the row isn't rendered — callers wrap in expect.poll
 * so a transiently rate-limited mount retries instead of hanging. */
async function balanceRow(page: Page, currency: string) {
  const row = page
    .getByLabel('Account balances')
    .getByRole('row')
    .filter({ has: page.getByRole('cell', { name: currency, exact: true }) })
    .first();
  await row.waitFor({ state: 'attached', timeout: 4_000 });
  const cells = row.getByRole('cell');
  const parse = async (i: number) => Number((await cells.nth(i).textContent())?.replace(/,/g, ''));
  return { free: await parse(1), used: await parse(2), total: await parse(3) };
}

/** Read the row from the mounted page first (the caller may already be
 * looking at it), reloading only if the mount came up empty — Portfolio
 * seeds via REST once per mount, so a rate-limited mount renders an
 * empty table until the next mount. */
async function readBalance(page: Page, currency: string) {
  try {
    return await balanceRow(page, currency);
  } catch {
    /* not rendered — fall through to reload-poll */
  }
  let latest: Wallet | undefined;
  await expect
    .poll(
      async () => {
        await page.reload();
        latest = await balanceRow(page, currency);
        return true;
      },
      { timeout: 45_000 },
    )
    .toBe(true);
  return latest!;
}

test.describe('smoke path', () => {
  test.setTimeout(120_000); // two real round trips + settle-poll reloads
  test.beforeEach(async () => {
    await seedBook();
  });

  test('login → subscribe → place order → close position', async ({ page }) => {
    // ── 1. login ──────────────────────────────────────────────────────
    await uiLogin(page, TAKER.email, TAKER.password);

    // REST context over the token the SPA minted — settle-state polling
    // rides the harness bucket, not the browser's (see HARNESS_XFF).
    const api = await balancesCtx(await pageToken(page));
    // Policy consent is versioned (Task 21.3.28) — re-record against the
    // live version so a republished policy can't close the ticket.
    await consentExecPolicy(api);

    // ── 2. subscribe — the book renders WS depth frames ───────────────
    // /trade/:symbol redirects into the workspace carrying the symbol in
    // the order draft; the taker is T1 → Lite by default, so switch to
    // Pro for the full ticket + book panel.
    await page.goto(SYMBOL_URL);
    await expect(page).toHaveURL(/\/workspace$/, { timeout: 15_000 });
    await page.getByRole('button', { name: /^pro/ }).click();
    await expect(page.getByRole('rowgroup', { name: /depth$/ }).first()).toBeVisible({
      timeout: 15_000,
    });
    // Depth-frame lag under parallel workers can exceed the default 5s
    // — the levels are resting GTC, they render on the next frame.
    await expect(page.getByLabel('ask 1.10010000')).toBeVisible({ timeout: 15_000 });
    await expect(page.getByLabel('bid 1.09990000')).toBeVisible({ timeout: 15_000 });

    // Baseline wallet state (balances accumulate across runs — assert deltas).
    const usdBefore = await apiBalance(api, 'USD');

    // ── 3. place order — BUY LIMIT crosses the seeded ask ─────────────
    // The ticket is dual-column (Binance-style): each side carries its own
    // Price/Quantity and a `Buy {base}`/`Sell {base}` submit — there is no
    // shared side toggle or "Submit Limit" button.
    const entry = page.getByLabel('Advanced order entry');
    await entry.getByLabel('Order type').selectOption('LIMIT');
    const buy = entry.getByLabel('Buy ticket');
    await buy.getByLabel('Price').fill('1.10010');
    await buy.getByLabel('Quantity').fill('1000');
    await buy.getByRole('button', { name: 'Buy EUR' }).click();
    await expect(page.getByText(/Order sent/i)).toBeVisible({ timeout: 15_000 });

    // Settlement proof (PHYSICAL_DELIVERY): 1000 EUR/USD @1.10010 moves
    // 1,100.10 USD available→locked pending T+2 delivery. REST waits for
    // the async journal leg; the Balances table then renders it.
    await pollApiBalance(api, 'USD', 'used').toBeCloseTo(usdBefore.used + 1100.1, 2);
    await page.goto('/portfolio');
    const usdAfterBuy = await readBalance(page, 'USD');
    expect(usdAfterBuy.used).toBeCloseTo(usdBefore.used + 1100.1, 2);
    expect(usdAfterBuy.free).toBeCloseTo(usdBefore.free - 1100.1, 2);
    expect(usdAfterBuy.total).toBeCloseTo(usdBefore.total, 2);
    const eurBefore = await readBalance(page, 'EUR');

    // ── 4. close — the offsetting SELL fills against the seeded bid ───
    // Back on the workspace via the symbol deep link so the order draft
    // carries EUR/USD again — Pro/lite mode persists in localStorage
    // (exc.ui-mode.v1) and the lazily-resolved `entry` locator rebinds.
    await page.goto(SYMBOL_URL);
    await expect(page).toHaveURL(/\/workspace$/, { timeout: 15_000 });
    const sell = entry.getByLabel('Sell ticket');
    await sell.getByLabel('Price').fill('1.09990');
    await sell.getByLabel('Quantity').fill('1000');
    await sell.getByRole('button', { name: 'Sell EUR' }).click();
    await expect(page.getByText(/Order sent/i).last()).toBeVisible({ timeout: 15_000 });

    // The sell leg segregates the 1,000 EUR deliverable — both legs now
    // sit pending settlement, i.e. the spot exposure is closed out.
    await pollApiBalance(api, 'EUR', 'used').toBeCloseTo(eurBefore.used + 1000, 2);
    await page.goto('/portfolio');
    const eurAfterSell = await readBalance(page, 'EUR');
    expect(eurAfterSell.used).toBeCloseTo(eurBefore.used + 1000, 2);
    await api.dispose();
  });
});
