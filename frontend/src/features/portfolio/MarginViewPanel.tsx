/**
 * Account positions view (Task 10.5.3.27 gate-coverage wiring,
 * Phase-19 Task 19.3.15) — GET /account/positions returns the
 * netting/hedging-mode-aware enriched view (position_mode, margin
 * level, ADL quintile decoration). Distinct from the real-time
 * private:positions feed above: this is the server-decorated margin
 * read, rendered as a table with the raw row one disclosure away so
 * every decorated field stays reachable.
 */
import { useQuery } from '@tanstack/react-query';

import { apiClient } from '@/app/runtime';
import { formatTs, ErrorBox, cardCls, tableCls, tdCls, thCls } from '@/lib/ui';

const fmtNum = (v: unknown) => {
  const n = typeof v === 'string' ? Number(v) : typeof v === 'number' ? v : NaN;
  return Number.isFinite(n) ? n.toLocaleString('en-US', { maximumFractionDigits: 8 }) : '—';
};
const fmtTs = (v: unknown) => (typeof v === 'string' && v !== '' ? formatTs(v) : '—');
const fmtText = (v: unknown) => {
  if (typeof v === 'string') return v === '' ? '—' : v;
  if (typeof v === 'number' || typeof v === 'boolean') return String(v);
  return '—';
};
const fmtLeverage = (v: unknown) => {
  const n = typeof v === 'string' ? Number(v) : typeof v === 'number' ? v : NaN;
  return Number.isFinite(n) ? `${n}×` : '—';
};

export function MarginViewPanel() {
  const q = useQuery({
    queryKey: ['account', 'positions-margin-view'],
    queryFn: () => apiClient.get<unknown>('/account/positions'),
    retry: false,
  });
  const rows: Record<string, unknown>[] = (() => {
    const d: unknown = q.data;
    const p = typeof d === 'object' && d !== null ? (d as Record<string, unknown>)['positions'] : d;
    return Array.isArray(p) ? (p as Record<string, unknown>[]) : [];
  })();

  return (
    <section className={`${cardCls} mt-4`} aria-label="Margin positions view">
      <div className="flex items-center justify-between">
        <h2 className="text-sm font-semibold">Margin view</h2>
        <button
          type="button"
          className="text-xs text-sky-300 hover:underline"
          onClick={() => void q.refetch()}
        >
          Refresh
        </button>
      </div>
      <p className="mb-2 mt-1 text-xs text-neutral-500">
        Netting/hedging-aware positions with margin level and ADL quintile decoration.
      </p>
      {q.isError && <ErrorBox error={q.error} />}
      {q.isPending ? (
        <p className="text-sm text-neutral-400">Loading margin view…</p>
      ) : rows.length === 0 ? (
        <p className="text-sm text-neutral-400">No positions in the decorated view.</p>
      ) : (
        <div className="overflow-x-auto">
          <table className={tableCls}>
            <thead>
              <tr>
                {[
                  'Symbol',
                  'Side',
                  'Qty',
                  'Entry',
                  'Mark',
                  'uPNL',
                  'ADL',
                  'Leverage',
                  'Updated',
                  '',
                ].map((h) => (
                  <th key={h} className={thCls}>
                    {h}
                  </th>
                ))}
              </tr>
            </thead>
            <tbody>
              {rows.map((r, i) => (
                <tr key={typeof r['position_id'] === 'number' ? r['position_id'] : i}>
                  <td className={`${tdCls} font-mono`}>{fmtText(r['symbol'])}</td>
                  <td className={tdCls}>{fmtText(r['side'])}</td>
                  <td className={`${tdCls} font-mono text-right`}>{fmtNum(r['quantity'])}</td>
                  <td className={`${tdCls} font-mono text-right`}>{fmtNum(r['entry_price'])}</td>
                  <td className={`${tdCls} font-mono text-right`}>{fmtNum(r['mark_price'])}</td>
                  <td className={`${tdCls} font-mono text-right`}>
                    {fmtNum(r['unrealized_pnl'] ?? r['upnl'])}
                  </td>
                  <td className={`${tdCls} text-right`}>{fmtText(r['adl_indicator'])}</td>
                  <td className={`${tdCls} font-mono text-right`}>
                    {fmtLeverage(r['effective_leverage'])}
                  </td>
                  <td className={`${tdCls} font-mono`}>{fmtTs(r['updated_at'])}</td>
                  <td className={tdCls}>
                    <details>
                      <summary className="cursor-pointer text-xs text-neutral-500">raw</summary>
                      <pre className="mt-1 max-h-48 overflow-auto rounded bg-neutral-950 p-2 text-xs text-neutral-400">
                        {JSON.stringify(r, null, 2)}
                      </pre>
                    </details>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}
    </section>
  );
}
