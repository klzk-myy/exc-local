# Runbook: `EdgeDDoSSuspected` — volumetric ingress reaching the origin edge

**Severity:** **P1 page** (`pagerduty-p1` + `#incident`) · **Rule:** `rate(haproxy_frontend_bytes_in_total{proxy="https_in"}[1m]) > 500e6` for 1m (`deploy/prometheus/rules/exchange-alerts.yml`) · **Domain:** spec §2.7 L3 → L1 when client-facing capacity is threatened; full procedure lives in [`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md) (Task 9.3.13). Companion alerts: [`edge-denies-sustained.md`](./edge-denies-sustained.md), [`waf-blocks-surge.md`](./waf-blocks-surge.md), [`waf-challenges-sustained.md`](./waf-challenges-sustained.md).

## Symptom

Origin ingress byte-rate exceeds 500 MB/s sustained for a minute. The provider volumetric layer should be absorbing L3/L4 floods — bytes at this rate *reaching origin* mean provider mitigation is bypassed, saturated, or the traffic is valid-looking L7 that volumetric filters don't classify. Client-facing impact (latency, conn setup failure, market-data lag) follows quickly if it holds.

## Diagnosis

1. **Run the playbook triage (≤5 min)** — classify volumetric vs L7 vs mixed per [`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md):
   - `haproxy_frontend_denied_connections_total` + stick-table shape (`show table st_req_per_ip` / `st_conn_per_ip` via the admin socket) — a broad deny cohort = flood; a narrow cohort at high conn rate = targeted churn.
   - Provider analytics: is volumetric mitigation *engaged and passing* (bytes arriving anyway → L7 flood) or *not engaged* (bypass → provider escalation immediately)?
2. **Confirm whitelisted clients unaffected** — `whitelist.map` sources must stay green; if the ladder is denying them, fix the map, don't relax thresholds mid-incident.
3. **Downstream pressure check** — is the byte volume translating to request load the services feel? Watch gateway `http_requests_total`, `queue_depth` (ipc-backbone dashboard), and `exchange_errors_total{tier="L3"}`. Edge-only pressure with flat service metrics = the ladders are holding.
4. **Legit-surge elimination** — before treating as attack: is this a scheduled event (market open burst, a client's announced data pull, a deploy artifact)? `throughput-collapse`/`http-latency-slo` alerts firing in the same window with *legitimate* session mix = capacity event, not DDoS → [`queue-depth-backlog.md`](./queue-depth-backlog.md) instead.

## Mitigation

Follow the playbook ladder — summarized; the playbook owns the full procedure:

| Step | Action |
|---|---|
| 1 | Provider volumetric on by default; confirm "Under Attack" mode for L7 pressure |
| 2 | Managed-challenge mode on API hostnames |
| 3 | Tighten edge rate ladder: `rate_abuse` 500→200, `err_abuse` 50→20 (`haproxy.cfg` + `haproxy -sf`) |
| 4 | Emergency `flood-block.map` entries for top talkers (`add map` via admin socket) |
| 5 | Stick-table inspection for attack shape; WS connection-churn → tighten `conn_over` 2000→500, not the request ladder (WS tunnels are request-rate exempt by design) |
| 6 | Origin still hot → circuit to `Maintenance` degradation mode via `ModeManager` ([`degradation-mode-active.md`](./degradation-mode-active.md)) — market data keeps flowing, writes halt fail-closed |

## Escalation

- **P1 from the start.** Page SRE on-call, announce in `#incident`, open the incident doc with attack profile (peak req/s, ASN cohort, duration).
- Escalate to the **provider's DDoS response channel** when bytes reach origin at this rate — that is by definition provider-absorption failure.
- Escalate to **P0** if client-facing writes or market data are impaired >15m despite `Maintenance` circuit — that is a venue-availability event, invoke [`incident-escalation.md`](./incident-escalation.md).

## Post-incident

- Revert emergency-tightened ladders via the same `haproxy.cfg` edit + reload — do not leave incident posture in place.
- Feed recurring top talkers into `flood-block.map`; review whether any legit client approached limits.
- Status-page entry + client notice for any visible degradation — `ops_incidents` row + `GET /api/v1/system/status` (Task 9.3.25 aggregator).
