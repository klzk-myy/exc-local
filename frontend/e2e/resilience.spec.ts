import { expect, test } from '@playwright/test';

import { RESIL, SYMBOL_URL, uiLogin } from './support';

/**
 * Fail-closed resilience path (Task 10.3.19): a dropped WebSocket must
 * surface the DISCONNECTED banner and lock order entry, and recovery
 * must restore live entry — the venue's flagship safety claim, asserted
 * end-to-end on the real socket (not a mocked store).
 *
 * The drop is injected with `page.routeWebSocket` — the only reliable
 * way to kill an *established* WS in Playwright (CDP
 * `emulateNetworkConditions(offline)` only blocks new connections and
 * leaves the socket alive). Every /ws/v1 connection is proxied
 * frame-for-frame; closing the routed pair simulates the network loss,
 * and the client's own reconnect (RECONNECT_SCHEDULE_MS caps at 10s,
 * lib/ws/constants.ts) lands on the route again for a real heal.
 */
test.describe('ws resilience', () => {
  test.setTimeout(60_000);

  test('socket drop → banner + locked entry → reconnect heals', async ({ page }) => {
    // Proxy every WS connection; keep a handle on the live pair so the
    // test can sever it mid-session.
    const live = new Set<{ close: () => void }>();
    await page.routeWebSocket(/\/ws\/v1/, (ws) => {
      const server = ws.connectToServer();
      ws.onMessage((message) => server.send(message));
      server.onMessage((message) => ws.send(message));
      const pair = {
        close: () => {
          ws.close();
          server.close();
          live.delete(pair);
        },
      };
      live.add(pair);
    });

    await uiLogin(page, RESIL.email, RESIL.password);
    await page.goto(SYMBOL_URL);
    await page.getByRole('button', { name: /^pro/ }).click();

    // WS AUTHENTICATED → the advanced ticket reports live order entry and
    // its submit is enabled (orderEntryEnabled: AUTHENTICATED|STALE only).
    const entry = page.getByLabel('Advanced order entry');
    await expect(page.getByText('order entry live')).toBeVisible({ timeout: 15_000 });
    const buySubmit = entry.getByLabel('Buy ticket').getByRole('button', { name: 'Buy EUR' });
    await expect(buySubmit).toBeEnabled();
    expect(live.size, 'no routed WS connection to sever').toBeGreaterThan(0);

    // Sever the socket mid-session — the client sees a real close.
    for (const conn of [...live]) conn.close();

    // Fail-closed assertions: bannerRequired(DISCONNECTED|RECONNECTING)
    // renders the red alert, and every order-entry submit locks.
    const banner = page.getByRole('alert').filter({ hasText: /DISCONNECTED/ });
    await expect(banner).toBeVisible({ timeout: 15_000 });
    await expect(page.getByText(/order entry locked/)).toBeVisible();
    await expect(buySubmit).toBeDisabled();

    // The reconnect attempt lands on the same route and proxied through
    // to the real server — banner clears, entry goes live again.
    await expect(banner).toHaveCount(0, { timeout: 25_000 });
    await expect(page.getByText('order entry live')).toBeVisible({ timeout: 25_000 });
    await expect(buySubmit).toBeEnabled();
  });
});
