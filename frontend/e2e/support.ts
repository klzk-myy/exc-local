import { expect, request, type APIRequestContext, type Page } from '@playwright/test';

/**
 * Shared e2e fixtures — the one place the harness talks to the live
 * stack. Test-harness API calls bypass the SPA and carry their own
 * X-Forwarded-For so the gateway keys §8.8 edge buckets on a distinct
 * client IP (EXC_TRUST_PROXY=1): the browser (proxied as 10.90.0.1)
 * and harness (10.90.0.2) never compete for rate-limit budget.
 */
export const API = 'http://127.0.0.1:8080';
export const HARNESS_XFF = { 'x-forwarded-for': '10.90.0.2' };

export const TAKER = { email: 'e2e.taker@example.com', password: 'E2e-passphrase-9' };
export const MAKER = { email: 'e2e.maker@example.com', password: 'E2e-passphrase-9' };
// Per-spec accounts: §8.8 concurrency caps evict the oldest session at
// 5/account — parallel specs sharing TAKER get revoked mid-run (observed
// as 401 cascades). Each new spec should use its own seeded account.
export const ORDERS = { email: 'e2e.orders@example.com', password: 'E2e-passphrase-9' };
export const RESIL = { email: 'e2e.resil@example.com', password: 'E2e-passphrase-9' };
// Seeded by services/cmd/seedadmin (Super Admin binding, idempotent).
export const ADMIN = { email: 'admin@exc.local', password: 'Password123!' };

interface LoginBody {
  access_token: string;
  refresh_token?: string;
  expires_in?: number;
  expires_at?: number | string;
  user_id?: number | string;
  email?: string;
  account_id?: number;
  roles?: string[];
  kyc_tier?: string;
}

/** Per-worker harness IP for anonymous (IP-keyed) rate buckets — POST
 * /auth/login is unauthenticated so every worker sharing 10.90.0.2
 * would contend on one bucket; an IP per worker isolates them. Authed
 * endpoints key on accountID (middleware/rate_limit.go §8.3) so this
 * changes nothing there. */
function workerXff(): Record<string, string> {
  const idx = Number(process.env['TEST_WORKER_INDEX'] ?? 0);
  return { 'X-Forwarded-For': `10.90.0.${100 + (idx % 100)}` };
}

/** Full login response for harness-side REST calls (seed/teardown, not UI). */
async function apiSession(email: string, password: string): Promise<LoginBody> {
  const ctx = await request.newContext({
    baseURL: API,
    extraHTTPHeaders: { ...workerXff() },
  });
  const res = await ctx.post('/api/v1/auth/login', { data: { email, password } });
  expect(res.ok(), `login ${email} ${res.status()}`).toBeTruthy();
  const body = (await res.json()) as LoginBody;
  await ctx.dispose();
  return body;
}

/** Bearer token for harness-side REST calls (seed/teardown, not UI). */
export async function apiLogin(email: string, password: string): Promise<string> {
  return (await apiSession(email, password)).access_token;
}

/** Login is rate-limited per XFF bucket AND sessions are capped at
 * 5/account (§8.8, evicts oldest) — repeated logins in a parallel suite
 * burn both. Cache per email per worker; one session serves every test
 * that only needs *a* session rather than the login UX itself. */
const sessionCache = new Map<string, Promise<LoginBody>>();
export function apiSessionCached(email: string, password: string): Promise<LoginBody> {
  let p = sessionCache.get(email);
  if (p === undefined) {
    p = apiSession(email, password);
    // Evict on rejection so a transient 429 doesn't poison later tests.
    p.catch(() => sessionCache.delete(email));
    sessionCache.set(email, p);
  }
  return p;
}

export async function apiLoginCached(email: string, password: string): Promise<string> {
  return (await apiSessionCached(email, password)).access_token;
}

/** Inject a harness login's session into the SPA before app JS runs —
 * for render-sweep specs where the *form* isn't the thing under test.
 * One cached session per account per worker replaces a real login per
 * test, which was pushing the account over the §8.8 5-session cap and
 * getting sibling sessions evicted (observed: 401 cascades). */
export async function seedSession(page: Page, email: string, password: string): Promise<void> {
  const body = await apiSessionCached(email, password);
  // Mirror features/auth/api.ts userFrom()/expiresAtMs() — a bare-token
  // blob loses `user.roles`, which is the useAdminRole() fallback that
  // unhides admin surfaces when the JWT carries no admin_role claim.
  const expiresAt =
    typeof body.expires_in === 'number' && body.expires_in > 0
      ? Date.now() + body.expires_in * 1000
      : null;
  await page.addInitScript(
    (sess) => {
      window.localStorage.setItem('exc.session.v1', JSON.stringify(sess));
    },
    {
      accessToken: body.access_token,
      refreshToken: body.refresh_token ?? null,
      accessTokenExpiresAt: expiresAt,
      user: {
        userId: body.user_id !== undefined ? String(body.user_id) : null,
        email: body.email ?? null,
        accountId: body.account_id ?? null,
        roles: body.roles,
        kycTier: body.kyc_tier ?? null,
      },
    },
  );
}

/** Real UI login — exercises the form the same way a user would and
 * leaves the SPA session in storage for subsequent page.goto() calls. */
export async function uiLogin(page: Page, email: string, password: string): Promise<void> {
  await page.goto('/login');
  await page.getByLabel('Email').fill(email);
  await page.getByLabel('Password').fill(password);
  await page.getByRole('button', { name: 'Sign in' }).click();
  await expect(page).not.toHaveURL(/\/login/, { timeout: 15_000 });
}

/**
 * Domain-level 404s the UI treats as empty state — NOT errors. Each
 * entry must name the endpoint whose 404 is a designed response:
 *   /deposits/{ccy} → NOT_FOUND when no nostro accounts are seeded for
 *   the currency (handler's empty-state contract, api/funding.go).
 */
const TOLERATED_404 = [/^\/api\/v1\/deposits\/[A-Z]{3}$/];

/**
 * 403s the §8.2 authz stack emits by design for a session-authenticated
 * admin: routes on the flags/ip-bans/fees/chargebacks/deprecation/fix /
 * cache-warm surfaces carry a SECOND gate — requireAdmin's `admin` JWT
 * scope check (services/internal/api/ipbans.go) — which is venue-side
 * only and never lands on user-session tokens (auth/registration.go
 * userSessionScopes). The pentest documents this as intended
 * defence-in-depth (tests/pentest/authz_test.go wrapDeny commentary:
 * "admin scope required" proves the §8.2 binding resolved) and the UI
 * renders AccessDeniedCard on it.
 *
 * Safe to tolerate ONLY for the Super Admin fixture whose binding is
 * control-probed in admin.spec.ts (GET /admin/audit → 200): a binding
 * failure would trip Wrap — "no active admin role binding" / a 403 on
 * every admin route — and the probe fails first rather than hiding here.
 */
const TOLERATED_403 = [/^\/api\/v1\/admin\//];

/**
 * 422s the Phase-23 sentiment handlers emit by design below the
 * 100-account publish floor (INSUFFICIENT_COHORT — the aggregate must
 * not be published at all; a dead cohort is a 422, per
 * internal/api/handlers_market_stats.go). The taker fixture's cohort is
 * always under the floor, so these endpoints honestly refuse — the
 * panels render their suppressed state, which is what the route sweep
 * asserts.
 */
const TOLERATED_422 = [
  /^\/api\/v1\/market\/(positioning|taker-volume)$/,
  /^\/api\/v1\/analytics\/(long-short-ratio|taker-flow)\//,
];

/** Install error watchers on a page and return the live error list.
 * Resource-load console lines ("Failed to load resource …") are skipped
 * in favour of response-level tracking, which carries the URL: a failed
 * lazy chunk still surfaces via pageerror + a non-2xx response, while a
 * designed domain 404 can be whitelisted by path instead of silencing
 * the whole class. */
export function watchErrors(page: Page): string[] {
  const errors: string[] = [];
  page.on('pageerror', (err) => errors.push(err.message));
  page.on('console', (msg) => {
    if (msg.type() === 'error' && !msg.text().startsWith('Failed to load resource')) {
      errors.push(msg.text());
    }
  });
  page.on('response', (res) => {
    const status = res.status();
    if (status < 400) return;
    const path = new URL(res.url()).pathname;
    if (status === 404 && TOLERATED_404.some((re) => re.test(path))) return;
    if (status === 403 && TOLERATED_403.some((re) => re.test(path))) return;
    if (status === 422 && TOLERATED_422.some((re) => re.test(path))) return;
    errors.push(`${status} ${res.url()}`);
  });
  return errors;
}

// ── Shared trading/wallet helpers (trade.spec + orders.spec) ────────

export const SYMBOL = 'EUR/USD';
export const SYMBOL_URL = `/trade/${encodeURIComponent(SYMBOL)}`;

export interface Wallet {
  free: number;
  used: number;
  total: number;
}

/** Bearer token minted by the UI login — mirrors the session-store read
 * order (sessionStorage wins over localStorage, src/lib/auth/session.ts). */
export async function pageToken(page: Page): Promise<string> {
  const token = await page.evaluate(() => {
    const raw =
      window.sessionStorage.getItem('exc.session.v1') ??
      window.localStorage.getItem('exc.session.v1');
    if (!raw) return null;
    try {
      return (JSON.parse(raw) as { accessToken?: string }).accessToken ?? null;
    } catch {
      return null;
    }
  });
  expect(token, 'SPA session token after login').toBeTruthy();
  return token as string;
}

export function balancesCtx(token: string) {
  return request.newContext({
    baseURL: API,
    extraHTTPHeaders: { Authorization: `Bearer ${token}`, ...HARNESS_XFF },
  });
}

/** Wallet row via the same REST surface the SPA reads — used for settle
 * polling so waiting on the async fill→journal leg doesn't burn page
 * mounts against the browser's edge bucket. */
export async function apiBalance(api: APIRequestContext, currency: string): Promise<Wallet> {
  let res = await api.get('/api/v1/account/balances');
  // Account-keyed rate bucket — bounded backoff on 429 so baseline reads
  // survive parallel-suite pressure the same way poll callers do.
  for (let attempt = 0; res.status() === 429 && attempt < 4; attempt++) {
    await new Promise((r) => setTimeout(r, 1000 * 2 ** attempt));
    res = await api.get('/api/v1/account/balances');
  }
  expect(res.ok(), `balances ${res.status()}`).toBeTruthy();
  const body = (await res.json()) as {
    balances: { currency: string; available: string; locked: string; total: string }[];
  };
  const row = body.balances.find((b) => b.currency === currency);
  expect(row, `balance row ${currency}`).toBeTruthy();
  return {
    free: Number(row!.available),
    used: Number(row!.locked),
    total: Number(row!.total),
  };
}

export function pollApiBalance(
  api: Parameters<typeof apiBalance>[0],
  currency: string,
  cell: 'free' | 'used',
) {
  // 429s are expected under parallel workers sharing the harness XFF
  // bucket — poll swallows them (returns null ≠ target) and retries on
  // the next interval instead of failing the test on a transient.
  return expect.poll(
    async () => {
      try {
        return (await apiBalance(api, currency))[cell];
      } catch {
        return null;
      }
    },
    { timeout: 30_000, intervals: [500, 1_000, 2_000, 5_000] },
  );
}

/** Symbol-scoped mass cancel — the engine book is WAL-persistent, so
 * stale resting orders must be cleared between runs. Must use the
 * symbol-scoped endpoint (DELETE /orders?symbol=), NOT /orders/all: the
 * all-instruments variant ignores ?symbol= and tries to cancel orders
 * resting on shards with no running engine in the dev stack, timing out
 * with GATEWAY_TIMEOUT_MATCHING_ENGINE. */
export async function massCancel(email: string, password: string): Promise<void> {
  const ctx = await request.newContext({
    baseURL: API,
    extraHTTPHeaders: {
      Authorization: `Bearer ${await apiLoginCached(email, password)}`,
      ...HARNESS_XFF,
    },
  });
  try {
    await massCancelCtx(ctx);
  } finally {
    await ctx.dispose();
  }
}

/** massCancel against an existing session ctx — preferred inside tests:
 * reuses the page's session instead of spending another slot on the
 * §8.8 per-account concurrency cap. */
export async function massCancelCtx(api: APIRequestContext): Promise<void> {
  for (let attempt = 0; ; attempt++) {
    const res = await api.delete(`/api/v1/orders?symbol=${encodeURIComponent(SYMBOL)}`);
    if (res.ok()) return;
    if (res.status() === 429 && attempt < 4) {
      await new Promise((r) => setTimeout(r, 1000 * 2 ** attempt));
      continue;
    }
    expect(res.ok(), `mass cancel ${res.status()}`).toBeTruthy();
  }
}

/** Record EXECUTION_POLICY consent for the session's account against the
 * currently-ACTIVE policy version (Task 21.3.28 gate — without it the
 * ticket is close-only). Reads the version live so a republished policy
 * doesn't stale the fixture. Idempotent server-side. */
export async function consentExecPolicy(api: APIRequestContext): Promise<void> {
  // Bounded backoff on 429 across BOTH calls — every endpoint shares the
  // account-keyed rate bucket, and consecutive suite runs can leave it
  // saturated.
  for (let attempt = 0; ; attempt++) {
    const pol = await api.get('/api/v1/execution-policy');
    if (pol.ok()) {
      const { policy } = (await pol.json()) as { policy: { version: string } };
      const res = await api.put('/api/v1/account/consent', {
        data: { consent_type: 'EXECUTION_POLICY', version: policy.version },
      });
      if (res.ok()) return;
      if (res.status() !== 429) {
        expect(res.ok(), `consent ${res.status()}`).toBeTruthy();
      }
    } else if (pol.status() !== 429) {
      expect(pol.ok(), `execution-policy ${pol.status()}`).toBeTruthy();
    }
    if (attempt >= 4) {
      throw new Error('execution-policy/consent stayed 429 through backoff');
    }
    await new Promise((r) => setTimeout(r, 1000 * 2 ** attempt));
  }
}
