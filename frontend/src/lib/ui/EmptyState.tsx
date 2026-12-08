/**
 * EmptyState — the shared "nothing here" surface. An empty panel must
 * always say *why* it's empty and, when the user can do something about
 * it, offer the next action (link or button) instead of a dead end.
 * Replaces per-site `No X` paragraphs that gave neither.
 */
import type { ReactNode } from 'react';

export function EmptyState({
  title,
  hint,
  action,
  compact = false,
}: {
  title: string;
  /** Why it's empty — the honest cause ("no prints yet", "no account funded"). */
  hint?: string;
  /** The next step — a Link, button, or short CTA. */
  action?: ReactNode;
  /** Tighter padding for table cells and thin panels. */
  compact?: boolean;
}) {
  return (
    <div
      className={`flex flex-col items-center justify-center gap-1 text-center ${
        compact ? 'p-3' : 'p-8'
      }`}
      role="status"
    >
      <p className="text-sm font-medium text-neutral-400">{title}</p>
      {hint !== undefined && <p className="max-w-sm text-xs text-neutral-500">{hint}</p>}
      {action !== undefined && <div className="mt-2">{action}</div>}
    </div>
  );
}
