# Runbook: `WAFBlocksSurge` — provider WAF block rate surge

**Severity:** P2 ticket (`pagerduty-p2-ticket` + `#exchange-ops`) · **Rule:** `rate(waf_block_total[5m]) > 500` for 2m (`deploy/prometheus/rules/exchange-alerts.yml`); metric feed is the provider Logpush exporter · **Domain:** spec §2.7 L3 — provider-side WAF (OWASP/CRS-class rules) in front of `api.exc.local` / `ws.exc.local`; complements the HAProxy edge ladder ([`edge-denies-sustained.md`](./edge-denies-sustained.md)).

## Symptom

The provider WAF is blocking more than 500 requests/sec for 2 minutes — SQLi/XSS/path-traversal-class signature matches, managed-rule score thresholds, or a custom rule. Blocked clients receive the provider's block page/403; traffic never reaches the edge HAProxy layer, so HAProxy deny counters stay flat while this fires.

## Diagnosis

1. **Break down by rule ID** in provider analytics (Cloudflare Security → Events / equivalent): the top firing rule IDs classify the surge:
   - **OWASP/CRS signature IDs** (e.g., 942xxx SQLi, 941xxx XSS) → injection probe pattern or a client sending payload-shaped content (e.g., free-text fields with quotes/angle brackets).
   - **Managed bot/score rules** → automated cohort; cross-check against known client user-agents.
   - **Custom rules** (our own `deploy/cloudflare/` ruleset) → a recent ruleset change may be over-matching.
2. **Legitimate-client regression check** (this is the alert's first question): did a client release or a new API field start emitting request shapes that trip CRS paranoia? Pull a sample of blocked `ray_id`s and inspect URI + content-type + ASN. A single account dominating = client bug or compromised credential, not a platform incident.
3. **Attack-shape check:** distributed sources, randomized paths/params, scanner UA strings, or payload entropy → real probe/attack; move to the DDoS playbook's L7 lane ([`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md)).
4. **Correlate with gateway error mix:** blocked traffic should show **no** corresponding `exchange_errors_total` rise (it never arrived). If gateway 4xx rise *together* with WAF blocks, the probe is partially bypassing the WAF — escalate.

## Mitigation

1. **Real attack:** blocks are already doing their job — verify provider "Under Attack"/challenge mode per the DDoS playbook ladder; no platform action needed unless blocks stop holding.
2. **Legitimate-client regression:**
   - Contact the client (Support Agent) with the blocked `ray_id` samples — the fix is on their payload encoding.
   - If a *platform* field/schema change introduced the pattern, roll back or relax the specific rule ID to *log-only* for the affected path — never disable the whole ruleset, and never whitelist an ASN to fix a rule problem.
3. **Over-broad custom rule:** tune the specific rule ID's sensitivity/exclusions in the provider ruleset (`deploy/cloudflare/` source of truth); redeploy via the ruleset pipeline, not the dashboard, so the change is versioned.
4. **Verify:** `waf_block_total` rate back under baseline (<50/s typical) while login/trade success rates for unaffected clients hold.

## Recovery / stand-down

- Any rule flipped to **log-only** during the incident must be flipped back to enforce once the client regression is fixed — a forgotten log-only rule is a silent hole in the L3 layer.
- Temporary allowlist entries added for the incident get a removal date in the ticket; review at close.
- Confirm the provider ruleset diff matches the versioned source in `deploy/cloudflare/` — dashboard-only changes are reverted to keep the repo as source of truth.

## Escalation

- P2 ticket. Escalate to **P1** if: blocks are accompanied by rising `WAFChallengesSustained`/`EdgeDDoSSuspected` (attack escalating through the ladder), legit-client blocks exceed a sustained 1% of that client's traffic, or the block rate keeps growing after challenge mode engages.
- Repeated false-positive classes on the same rule ID → tune or retire that rule at next provider-ruleset review; log it in the post-incident follow-ups.
