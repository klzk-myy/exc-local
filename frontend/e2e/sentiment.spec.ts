import { expect, test } from '@playwright/test';

import { ORDERS, seedSession, watchErrors } from './support';

/**
 * Sentiment-panel honesty contract — the Phase-23 anonymity floor
 * (≥100 distinct accounts) is never met on the dev seed, so every
 * cohort endpoint answers 422 INSUFFICIENT_COHORT by design (the code
 * is already whitelisted in support.ts). The panel must render that
 * refusal as an explicit error state — never a silent empty table or a
 * fabricated ratio. A run that shows live ratios without the floor
 * being met is the regression this spec exists to catch.
 */
test.describe('sentiment panel', () => {
  test.beforeEach(async ({ page }) => {
    await seedSession(page, ORDERS.email, ORDERS.password);
  });

  test('below-floor cohort renders explicit INSUFFICIENT_COHORT states', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    await page.goto('/analytics');
    const panel = page.getByRole('region', { name: 'Sentiment & positioning' });
    await expect(panel).toBeVisible({ timeout: 15_000 });

    // Long/short section: 422 → ErrorBox naming the floor, not a table.
    await expect(
      panel.getByText(/INSUFFICIENT_COHORT.*100-account anonymity floor/i).first(),
      'long/short floor state',
    ).toBeVisible({ timeout: 15_000 });

    // Taker flow carries the same contract — both refusals must show.
    const refusals = panel.getByText(/INSUFFICIENT_COHORT/);
    await expect(refusals, 'expected ≥2 refused sections (long/short + taker)').toHaveCount(2, {
      timeout: 15_000,
    });

    // And nothing fabricates: no long/short ratio table may render.
    await expect(panel.getByRole('columnheader', { name: 'L/S' })).toHaveCount(0);

    expect(consoleErrors, `console errors:\n${consoleErrors.join('\n')}`).toHaveLength(0);
  });
});
