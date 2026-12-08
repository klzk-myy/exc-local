import type { FeatureNavItem } from '@/app/manifest';

export const nav: FeatureNavItem[] = [
  { label: 'Ops Board', to: '/ops', section: 'Admin', group: 'Platform Ops', order: 50 },
  { label: 'Fleet', to: '/ops/fleet', section: 'Admin', group: 'Platform Ops', order: 51 },
  { label: 'Releases', to: '/ops/releases', section: 'Admin', group: 'Platform Ops', order: 52 },
];
