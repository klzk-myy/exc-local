import { expect, request, test } from '@playwright/test';

import { API, HARNESS_XFF, ORDERS, pageToken, seedSession, watchErrors } from './support';

/**
 * Export-jobs e2e — the async export loop the route sweep only mounts:
 * history explorer → "Export CSV" enqueue → Reports → Downloads job row
 * → gateway export sweep completes it → Download button streams the
 * artifact (CH-backed render, owner-scoped link).
 *
 * The sweep drains once a minute (gateway exportSvc.Run cadence), so
 * create→complete takes up to ~70s; the panel's own 3s active-job poll
 * flips the row to a Download button without a manual refresh.
 */
test.describe('export jobs', () => {
  test.beforeEach(async ({ page }) => {
    await seedSession(page, ORDERS.email, ORDERS.password);
  });

  test('explorer enqueue → reports job row → completed download', async ({ page }) => {
    test.setTimeout(150_000); // covers the 1-minute export sweep + slack
    const consoleErrors = watchErrors(page);

    // Enqueue through the real UI path — the trades dataset is the
    // explorer default and EUR/USD has live CH rows.
    await page.goto('/explorer');
    await page.getByRole('button', { name: 'Export CSV', exact: true }).click();
    const ack = page.getByText(/Export job #\d+ queued/);
    await expect(ack, 'export enqueue ack').toBeVisible({ timeout: 15_000 });
    const jobId = Number((await ack.textContent())!.match(/#(\d+)/)![1]);

    // Wait for the 1-minute export sweep harness-side — page-mounted
    // polling shares the browser's edge bucket and the panel's 3s poll
    // freezes on a transient under parallel-suite pressure (same pattern
    // as pollApiBalance for the async settle leg).
    const api = await request.newContext({
      baseURL: API,
      extraHTTPHeaders: {
        Authorization: `Bearer ${await pageToken(page)}`,
        ...HARNESS_XFF,
      },
    });
    try {
      await expect
        .poll(
          async () => {
            const r = await api.get(`/api/v1/export-jobs/${jobId}`);
            if (!r.ok()) return null;
            const j = (await r.json()) as { status?: string };
            return j.status === 'COMPLETED' ? 'COMPLETED' : (j.status ?? null);
          },
          { timeout: 120_000, intervals: [2_000, 5_000, 10_000] },
        )
        .toBe('COMPLETED');
    } finally {
      await api.dispose();
    }

    // COMPLETED + a live 24h link renders the Download button — the row
    // must exist on first paint now that the job is done.
    await page.goto('/reports');
    const idCell = page.getByRole('cell', { name: `#${jobId}`, exact: true });
    await expect(idCell, `job #${jobId} row in Reports`).toBeVisible({ timeout: 15_000 });
    const row = idCell.locator('xpath=ancestor::tr');
    const downloadBtn = row.getByRole('button', { name: 'Download' });
    await expect(downloadBtn, `job #${jobId} completed but no download link`).toBeVisible({
      timeout: 15_000,
    });

    // saveBlob() fires a browser download event with the server filename
    // (Content-Disposition beats the frontend fallback): {kind}_{SYMBOL}_{id}.{fmt}.
    const dlEvent = page.waitForEvent('download');
    await downloadBtn.click();
    const download = await dlEvent;
    expect(download.suggestedFilename()).toBe(`trades_EUR-USD_${jobId}.csv`);

    expect(consoleErrors, `console errors:\n${consoleErrors.join('\n')}`).toHaveLength(0);
  });
});
