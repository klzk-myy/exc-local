import { expect, test } from '@playwright/test';

import { ORDERS, seedSession, watchErrors } from './support';

/**
 * Funding happy path — the deposit-intent flow the route sweep only
 * mounts: currency select → declare an incoming wire (POST /deposits,
 * Idempotency-Key'd) → registered PENDING row lands in the pending
 * list. The nostro instructions card may 404 in dev (no seeded nostro
 * accounts — already whitelisted); the intent form is independent of it.
 */
test.describe('funding', () => {
  test.beforeEach(async ({ page }) => {
    await seedSession(page, ORDERS.email, ORDERS.password);
  });

  test('deposit intent registers PENDING and lists under pending deposits', async ({ page }) => {
    const consoleErrors = watchErrors(page);

    await page.goto('/funding'); // Deposit tab is the default.

    // Declare a wire — unique amount makes the pending row unambiguous.
    const amount = `2${Math.floor(100 + Math.random() * 800)}`;
    await page.getByLabel(/Amount \(USD\)/).fill(amount);
    await page.getByRole('button', { name: 'Register deposit' }).click();

    // The success callout carries the real deposit id + status.
    await expect(
      page.getByText(/Deposit #\d+ (already )?registered— status PENDING/),
      'deposit registration ack',
    ).toBeVisible({ timeout: 15_000 });

    // The pending list reflects the new intent (amount + currency).
    await expect(
      page.getByText(new RegExp(`^${amount}(\\.\\d+)?\\s*USD$`)),
      'pending deposit row',
    ).toBeVisible({ timeout: 15_000 });

    expect(consoleErrors, `console errors:\n${consoleErrors.join('\n')}`).toHaveLength(0);
  });
});
