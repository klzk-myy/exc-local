/** Enum token → display text at the edge: `SAME_DAY`→`Same day`,
 * `AUTHENTICATED`→`Authenticated`, `IN_PROGRESS`→`In progress`. */
export function humanToken(s: string | null | undefined): string {
  if (s === null || s === undefined || s === '') return '—';
  return s
    .replaceAll('_', ' ')
    .toLowerCase()
    .replace(/^./, (c) => c.toUpperCase());
}
