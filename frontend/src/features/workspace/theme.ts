/**
 * Light/dark theme preference (Task 10.3.14 item 5) — shared store;
 * AppShell's root carries `data-theme` and `theme.css` (loaded globally
 * via index.css) remaps the neutral palette app-wide.
 */
import { create } from 'zustand';
import { persist } from 'zustand/middleware';

export type Theme = 'dark' | 'light';

interface ThemeState {
  theme: Theme;
  setTheme: (t: Theme) => void;
}

export const useTheme = create<ThemeState>()(
  persist(
    (set) => ({
      theme: 'dark',
      setTheme: (theme) => set({ theme }),
    }),
    { name: 'exc.theme.v1' },
  ),
);
