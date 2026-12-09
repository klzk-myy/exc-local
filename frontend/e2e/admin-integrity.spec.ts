import { expect, test } from '@playwright/test';

import { ADMIN, seedSession, watchErrors } from './support';

/**
 * Admin-integrity interaction — the ReconPanel run-history drill-down
 * the admin render sweep never exercises: latest-run badge → click a
 * run → per-run findings endpoint loads → table or the honest
 * "verified clean" message. Asserts the Super Admin binding resolves
 * (no AccessDeniedCard) and recon evidence renders for real runs.
 */
test.describe('admin integrity', () => {
  test.beforeEach(async ({ page }) => {
    await seedSession(page, ADMIN.email, ADMIN.password);
  });

  test('recon panel drills a run into its findings', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    await page.goto('/admin/integrity');
    const panel = page.getByRole('region', { name: 'Reconciliation' });
    await expect(panel).toBeVisible({ timeout: 15_000 });

    // Binding resolved — no denial card; latest run badge + metadata.
    await expect(page.getByTestId('access-denied')).toHaveCount(0);
    await expect(panel.getByText(/run #\d+/)).toBeVisible({ timeout: 15_000 });

    // Drill the most recent run — the header swaps to its findings.
    const runBtn = panel.getByRole('button', { name: /^#\d+ / }).first();
    const runLabel = await runBtn.textContent();
    await runBtn.click();
    const runId = Number(runLabel!.match(/#(\d+)/)![1]);
    await expect(panel.getByText(`Findings — run #${runId}`)).toBeVisible({ timeout: 15_000 });

    // Deterministic contract: either a findings table renders, or the
    // run's honest clean message — never a blank section.
    const clean = panel.getByText('No findings — the run verified clean.');
    const table = panel.locator('table');
    const cleanVisible = await clean.isVisible().catch(() => false);
    const tableVisible = await table
      .first()
      .isVisible()
      .catch(() => false);
    expect(
      cleanVisible || tableVisible,
      `run #${runId} rendered neither findings nor the clean message`,
    ).toBeTruthy();

    expect(consoleErrors, `console errors:\n${consoleErrors.join('\n')}`).toHaveLength(0);
  });
});
