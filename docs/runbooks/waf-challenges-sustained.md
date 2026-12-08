# Runbook: `WAFChallengesSustained` — sustained provider managed-challenge volume

**Severity:** P2 ticket (`pagerduty-p2-ticket` + `#exchange-ops`) · **Rule:** `rate(waf_challenge_total[5m]) > 1000` for 5m (`deploy/prometheus/rules/exchange-alerts.yml`); metric feed is the provider Logpush exporter · **Domain:** spec §2.7 L3 — provider managed-challenge layer (JS/Turnstile-class challenges) between clients and the edge; see [`waf-blocks-surge.md`](./waf-blocks-surge.md) for the block-side counterpart and [`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md) for the full L7 ladder.

## Symptom

The provider is issuing more than 1000 challenges/sec sustained for 5 minutes. Challenges mean the WAF *suspects* rather than *convicts*: each challenged request costs the client a round-trip and must be solved before it reaches the edge. Two readings: an L7 flood is in progress and the challenge layer is correctly absorbing it — or a challenge rule is over-matching real clients.

## Diagnosis

1. **Challenge solve rate** in provider analytics — this is the discriminator:
   - **Low solve rate (<20%)** → bot cohort can't solve → real attack; the challenge layer is working. Shift attention upstream: attack size, source diversity, whether `WAFBlocksSurge`/`EdgeDDoSSuspected` are also firing.
   - **High solve rate (>70%)** → real humans/API clients are being challenged → an over-broad challenge rule (a UA allowlist miss, a new client UA, a ruleset deploy). Identify the top challenged URIs and UA strings.
2. **Which rule is challenging** — same rule-ID breakdown as `WAFBlocksSurge`: managed challenge rules vs our custom ruleset (`deploy/cloudflare/`). A spike timed to a ruleset deploy points at the newest rule.
3. **API vs browser split** — challenges are hostile to non-browser API clients (they can't run JS/Turnstile). If challenged traffic is dominated by API user-agents on `api.*`, a rule is mis-scoped: API paths should be gated by token auth + rate ladder, not challenges. Check the rule's hostname/path scope.
4. **Whitelist coverage** — known institutional FIX/REST clients and health-check sources must be on the provider bypass/allowlist (and `whitelist.map` at HAProxy). Challenged whitelisted sources = stale allowlist; fix the list, not the thresholds.

## Mitigation

1. **Confirmed L7 attack:** challenge mode is the intended absorption layer — keep it, and step up the DDoS playbook ladder if volume keeps climbing: tighten `rate_abuse`/`err_abuse`, then provider "Under Attack" mode, then origin `Maintenance` circuit as last resort.
2. **Over-broad rule:** re-scope the rule (exclude API paths / add UA + ASN allowances) in the versioned ruleset and redeploy — do not widen a global allowlist; a too-wide allowlist is the standing bypass an attacker wants.
3. **Client UA regression:** a client shipping a new library/UA that trips bot-score rules → have the client pin a compliant UA, or add a scoped allowlist entry for that client's authenticated API tokens.
4. **Verify:** challenge rate returns under ~100/s **and** challenge solve rate normalizes; legit-client error rate (`exchange_errors_total{tier="L3"}` + login success) unaffected.

## Recovery / stand-down

- If challenge mode was widened for an attack ("Under Attack" mode, broader rule scope), restore the normal scope once the attack window closes — sustained challenge coverage taxes every legitimate client a round-trip.
- Any scoped allowlist/bypass entries added during the incident get a removal date; review at close.
- Reconcile the provider ruleset with `deploy/cloudflare/` — revert dashboard-only drift.

## Escalation

- P2 ticket. Escalate to **P1** if the challenge layer saturates and requests start reaching the origin unfiltered (watch `EdgeDDoSSuspected` / HAProxy frontend rate), or if real clients are being challenged at a rate that produces client-visible failures for >15m.
- Post-incident: record top challenged rule IDs and the solve-rate split; recurring over-match on the same rule → ruleset review item (same loop as `WAFBlocksSurge`).
