/**
 * Admin dashboard (Phase-10 Task 10.3.6) — the backoffice landing
 * surface: user lookup, support-queue counters, system health, audit
 * log, dual-control queue, and the live instrument-management panel
 * (Task 10.3.5 over the Phase-15 Task 15.3.2 lifecycle API).
 *
 * `/api/v1/admin/ops-board` is live (Phase-15 Task 15.3.12 — supersedes
 * the earlier registered-stub deferral note); the ops feature renders it
 * plus the live health surface.
 */
import { apiClient } from '@/app/runtime';
import { useBoundAdminApi, EnvSwitcher, EnvWatermark } from '@/lib/env';

import { RequireAdmin } from './RequireAdmin';
import { useAdminRole } from './adminRole';
import { HealthPanel } from './HealthPanel';
import { AuditLogPanel } from './AuditLogPanel';
import { SupportQueuePanel } from './SupportQueuePanel';
import { UserLookupPanel } from './UserLookupPanel';
import { DualControlPanel } from './DualControlPanel';
import { InstrumentsPanel } from './InstrumentsPanel';
import { ConsolesPanel } from './ConsolesPanel';

export default function AdminPage() {
  return (
    <RequireAdmin>
      <AdminDashboard />
    </RequireAdmin>
  );
}

const SECTIONS = [
  { id: 'admin-health', label: 'System health' },
  { id: 'admin-lookup', label: 'User lookup' },
  { id: 'admin-queue', label: 'Support queue' },
  { id: 'admin-dual', label: 'Dual control' },
  { id: 'admin-audit', label: 'Audit log' },
  { id: 'admin-instruments', label: 'Instruments' },
  { id: 'admin-consoles', label: 'Consoles' },
] as const;

function AdminDashboard() {
  const adminApi = useBoundAdminApi(apiClient);
  const role = useAdminRole();
  return (
    <div className="mx-auto max-w-6xl p-6">
      <EnvWatermark />
      <div className="mb-6 flex flex-wrap items-center justify-between gap-3">
        <h1 className="text-2xl font-semibold">Admin console</h1>
        <div className="flex items-center gap-3">
          <EnvSwitcher />
          {role !== null && (
            <span
              className="rounded bg-sky-500/20 px-2 py-0.5 text-xs font-medium text-sky-300"
              data-testid="admin-role-badge"
              title="Client-side hint only — the server is the authorizer"
            >
              {role}
            </span>
          )}
        </div>
      </div>
      <nav
        aria-label="Admin sections"
        className="sticky top-0 z-10 -mx-6 mb-4 flex flex-wrap gap-1 border-b border-neutral-800 bg-neutral-950/95 px-6 py-2 backdrop-blur"
      >
        {SECTIONS.map((s) => (
          <a
            key={s.id}
            href={`#${s.id}`}
            className="rounded px-2 py-1 text-xs text-neutral-400 hover:bg-neutral-800 hover:text-neutral-200"
          >
            {s.label}
          </a>
        ))}
      </nav>
      <div className="grid gap-4 lg:grid-cols-2">
        <div id="admin-health" className="scroll-mt-16">
          <HealthPanel adminApi={adminApi} systemApi={apiClient} />
        </div>
        <div id="admin-lookup" className="scroll-mt-16">
          <UserLookupPanel adminApi={adminApi} />
        </div>
        <div id="admin-queue" className="scroll-mt-16">
          <SupportQueuePanel adminApi={adminApi} />
        </div>
        <div id="admin-dual" className="scroll-mt-16">
          <DualControlPanel adminApi={adminApi} />
        </div>
        <div id="admin-audit" className="scroll-mt-16 lg:col-span-2">
          <AuditLogPanel adminApi={adminApi} />
        </div>
        <div id="admin-instruments" className="scroll-mt-16 lg:col-span-2">
          <InstrumentsPanel adminApi={adminApi} api={apiClient} />
        </div>
        <div id="admin-consoles" className="scroll-mt-16 lg:col-span-2">
          <ConsolesPanel adminApi={adminApi} />
        </div>
      </div>
    </div>
  );
}
