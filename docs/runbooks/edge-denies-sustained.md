# Runbook: `EdgeDeniesSustained` — sustained HAProxy deny rate at the edge

**Severity:** P2 ticket (`pagerduty-p2-ticket` + `#exchange-ops`) · **Rule:** `rate(haproxy_frontend_denied_connections_total{proxy="https_in"}[5m]) > 100` for 5m (`deploy/prometheus/rules/exchange-alerts.yml`) · **Domain:** spec §2.7 L3 — edge/protocol tier; HAProxy `https_in` frontend deny counters (`deploy/edge/`, `haproxy.cfg` rate ladder + `geo-block.map` + `whitelist.map`).

## Symptom

The edge is denying more than 100 connections/sec sustained for 5 minutes. Denies come from the HAProxy rate ladder (`rate_abuse`, `err_abuse`, `conn_over` stick-table classes) or the geo/flood block maps — the connection never reaches the gateway, so clients see TCP resets or 403s at the edge, not RFC 7807 bodies.

## Diagnosis

1. **Shape the deny cohort** — inspect the stick tables on the admin socket:

   ```sh
   echo "show table st_req_per_ip" | socat /run/haproxy/admin.sock -
   echo "show table st_err_per_ip"  | socat /run/haproxy/admin.sock -
   echo "show table st_conn_per_ip" | socat /run/haproxy/admin.sock -
   ```

   - **Small IP cohort topping the tables** → single-source abuse or a misconfigured client (auth-storm retry loop, scanner, broken SDK backoff). Confirm against `haproxy_frontend_http_requests_total` by source where labeled.
   - **Broad/distributed cohort** → attack shape; treat as incipient DDoS and open [`edge-ddos-suspected.md`](./edge-ddos-suspected.md) / [`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md) triage.
2. **Check which class is firing** — `rate_abuse` (request rate) vs `err_abuse` (error rate) vs `conn_over` (connection churn) vs map denies (`geo-block`/`flood-block`). `err_abuse`-dominant spikes often mean a client release emitting malformed requests, not malice.
3. **Whitelist integrity** — confirm `whitelist.map` entries are *not* in the denied cohort (`show map /etc/haproxy/whitelist.map`). A whitelisted client being denied means the map didn't reload (`haproxy -sf`) or the client changed egress IP — do not relax ladders to fix it.
4. **Correlate with gateway L3** — edge denies should *reduce* `exchange_errors_total{tier="L3"}` pressure at the gateway. If gateway L3 rejections are also spiking, the flood is partially leaking through the edge → escalate per DDoS playbook.

## Mitigation

1. **Single-source abuse:** ban at the application tier so the deny is explicit and auditable — `PUT /api/v1/admin/ip-bans/{ip}` (Task 5.3.34, L3 progressive ban §2.7.2); Support Agent engages the account owner if it is a real client.
2. **Misconfigured client:** contact the account owner; the deny is already safe (fail-closed at edge, no state touched). Do not whitelist a misbehaving client — the ladder is protecting shared capacity.
3. **Attack shape:** follow the mitigation ladder in [`../../deploy/edge/ddos-playbook.md`](../../deploy/edge/ddos-playbook.md) — provider challenge mode, tighten `rate_abuse` 500→200 / `err_abuse` 50→20 via `haproxy.cfg` + `haproxy -sf`, emergency `flood-block.map` entries for top talkers.
4. **Verify resolution:** deny rate back under ~10/s for 10m **and** whitelisted-client success rate unchanged. The alert's 5m `for` window self-clears once the rate drops.

## Recovery / stand-down

- Remove incident-time `flood-block.map` entries once the source cohort stops recurring — stale edge blocks are invisible to application metrics and silently deny real clients who inherit the IPs.
- Application `ip_bans` rows added for a misconfigured client should be scoped/TTL'd per the L3 progressive-ban policy, not left permanent by default.
- Revert any ladder thresholds tightened during the incident via `haproxy.cfg` + `haproxy -sf`.

## Escalation

- P2 by default. Escalate to **P1** if: denies are distributed (DDoS posture), legit clients are being denied, or the deny rate keeps climbing past 500/s after ladder tightening → [`edge-ddos-suspected.md`](./edge-ddos-suspected.md).
- Recurring single-source denies for the same account across two incidents → feed the source into `ip_bans` permanently and open a client-behavior ticket; recurring *map* denies → review geo/flood map provenance.
