// Swappable SV++ Theme Engine:
// All visual surfaces (App shell, Dockview, CodeMirror 6, WaveformCanvas,
// ConeSchematic, and Evidence badges) bind to semantic CSS custom properties
// driven by `document.documentElement.dataset.theme` and persisted in
// `localStorage` under `svpp.theme`.
//
// Default: `graphite-mono-light` (IDE-Grade Chrome, Color System & Motion),
// paired with `graphite-mono-dark`, Apple Calendar Light/Dark,
// Silicon Dark, High Contrast Light, plus hardware EDA presets
// (`obsidian-eda-dark` and `slate-eda-hybrid`).

/** Identifier of any built-in SV++ workbench color theme preset. */
export type ThemeId =
  | "archival-lab-light"
  | "archival-lab-dark"
  | "graphite-mono-light"
  | "graphite-mono-dark"
  | "apple-calendar-light"
  | "apple-calendar-dark"
  | "silicon-dark"
  | "high-contrast"
  | "obsidian-eda-dark"
  | "slate-eda-hybrid";

/** Complete color theme preset definition with semantic CSS custom property tokens. */
export interface StudioTheme {
  id: ThemeId;
  label: string;
  shortLabel: string;
  colorScheme: "light" | "dark";
  tokens: Record<string, string>;
}

/** Resolved concrete color palette consumed by the `svWave` Canvas2D renderer. */
export interface WaveformPalette {
  bg: string;
  rowAlt: string;
  rowCone: string;
  rulerBg: string;
  grid: string;
  border: string;
  text: string;
  muted: string;
  one: string;
  zero: string;
  x: string;
  xFill: string;
  z: string;
  zFill: string;
  busFill: string;
  busStroke: string;
  c1: string;
  c2: string;
  annErr: string;
  annWarn: string;
  annInfo: string;
  groupBg?: string;
  groupAccent?: string;
}

/** Default light theme applied on fresh launch (`"archival-lab-light"`). */
export const DEFAULT_THEME_ID: ThemeId = "archival-lab-light";
/** `localStorage` key storing the user's selected {@link ThemeId}. */
export const THEME_STORAGE_KEY = "svpp.theme";

/** Ordered list of all built-in light, dark, high-contrast, and EDA workbench themes. */
export const STUDIO_THEMES: readonly StudioTheme[] = [
  {
    id: "archival-lab-light",
    label: "Warm Archival Light",
    shortLabel: "Archival Light",
    colorScheme: "light",
    tokens: {
      "--bg": "#f6f5f1",
      "--chrome": "#eeece5",
      "--sidebar": "#eae7de",
      "--surface": "#fdfcfa",
      "--surface-2": "#f1efe9",
      "--elevated": "#fdfcfa",
      "--cmd-bg": "rgba(34, 33, 30, 0.05)",
      "--border": "#e3e0d7",
      "--border-strong": "#d5d0c4",
      "--text": "#22211e",
      "--text-2": "#55524a",
      "--muted": "#6a665d",
      "--accent": "#1d5f5b",
      "--accent-soft": "#e3eeeb",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#1d5f5b",
      "--copilot-accent-soft": "rgba(29, 95, 91, 0.11)",
      "--copilot-accent-border": "rgba(29, 95, 91, 0.34)",
      "--hl-line": "#fbf1d9",
      "--hover": "rgba(34, 33, 30, 0.05)",
      "--st-one": "#2f7a4c",
      "--st-zero": "#3b5bc4",
      "--st-cex": "#b4471b",
      "--st-z": "#9a6700",
      "--st-error": "#b42318",
      "--st-covered": "#3b5bc4",
      "--wave-bg": "#fdfcfa",
      "--wave-row-alt": "#f7f5ef",
      "--wave-row-cone": "rgba(180, 71, 27, 0.09)",
      "--wave-ruler-bg": "#eeece5",
      "--wave-grid": "rgba(34, 33, 30, 0.065)",
      "--wave-border": "#d9d5ca",
      "--wave-text": "#22211e",
      "--wave-muted": "#6a665d",
      "--wave-one": "#2f7a4c",
      "--wave-zero": "#22211e",
      "--wave-x": "#b4471b",
      "--wave-x-fill": "rgba(180, 71, 27, 0.11)",
      "--wave-z": "#9a6700",
      "--wave-z-fill": "rgba(154, 103, 0, 0.11)",
      "--wave-bus-fill": "rgba(59, 91, 196, 0.08)",
      "--wave-bus-stroke": "#3b5bc4",
      "--wave-c1": "#1d5f5b",
      "--wave-c2": "#3b5bc4",
      "--wave-ann-err": "#b4471b",
      "--wave-ann-warn": "#9a6700",
      "--wave-ann-info": "#1d5f5b",
      "--wave-group-bg": "#f1efe9",
      "--wave-group-accent": "#1d5f5b",
    },
  },
  {
    id: "archival-lab-dark",
    label: "Warm Archival Dark",
    shortLabel: "Archival Dark",
    colorScheme: "dark",
    tokens: {
      "--bg": "#1e1e1c",
      "--chrome": "#232321",
      "--sidebar": "#1f1f1d",
      "--surface": "#1b1b19",
      "--surface-2": "#2a2a27",
      "--elevated": "#2d2d29",
      "--cmd-bg": "rgba(255, 255, 255, 0.065)",
      "--border": "#353430",
      "--border-strong": "#46443e",
      "--text": "#e6e3dc",
      "--text-2": "#c3c0b6",
      "--muted": "#9c988d",
      "--accent": "#5fb3ab",
      "--accent-soft": "#263735",
      "--accent-ink": "#111615",
      "--copilot-accent": "#5fb3ab",
      "--copilot-accent-soft": "rgba(95, 179, 171, 0.16)",
      "--copilot-accent-border": "rgba(95, 179, 171, 0.42)",
      "--hl-line": "#3a3322",
      "--hover": "rgba(255, 255, 255, 0.055)",
      "--st-one": "#5dbb82",
      "--st-zero": "#8fa8f0",
      "--st-cex": "#f08a5d",
      "--st-z": "#e0ae4a",
      "--st-error": "#f2766b",
      "--st-covered": "#8fa8f0",
      "--wave-bg": "#171715",
      "--wave-row-alt": "#1c1c1a",
      "--wave-row-cone": "rgba(240, 138, 93, 0.14)",
      "--wave-ruler-bg": "#232321",
      "--wave-grid": "rgba(230, 227, 220, 0.065)",
      "--wave-border": "#353430",
      "--wave-text": "#e6e3dc",
      "--wave-muted": "#9c988d",
      "--wave-one": "#5dbb82",
      "--wave-zero": "#c3c0b6",
      "--wave-x": "#f08a5d",
      "--wave-x-fill": "rgba(240, 138, 93, 0.20)",
      "--wave-z": "#e0ae4a",
      "--wave-z-fill": "rgba(224, 174, 74, 0.16)",
      "--wave-bus-fill": "rgba(143, 168, 240, 0.13)",
      "--wave-bus-stroke": "#8fa8f0",
      "--wave-c1": "#5fb3ab",
      "--wave-c2": "#e0ae4a",
      "--wave-ann-err": "#f08a5d",
      "--wave-ann-warn": "#e0ae4a",
      "--wave-ann-info": "#5fb3ab",
      "--wave-group-bg": "#232321",
      "--wave-group-accent": "#5fb3ab",
    },
  },
  {
    id: "graphite-mono-light",
    label: "Graphite Mono Light",
    shortLabel: "Graphite Light",
    colorScheme: "light",
    tokens: {
      "--bg": "#ffffff",
      "--chrome": "#f6f6f7",
      "--sidebar": "#f3f3f5",
      "--surface": "#ffffff",
      "--surface-2": "#f9f9fa",
      "--elevated": "#ffffff",
      "--cmd-bg": "rgba(0, 0, 0, 0.048)",
      "--border": "#e4e4e7",
      "--border-strong": "#d4d4d8",
      "--text": "#18181b",
      "--text-2": "#3f3f46",
      "--muted": "#71717a",
      "--accent": "#18181b",
      "--accent-soft": "rgba(24, 24, 27, 0.08)",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#4f46e5",
      "--copilot-accent-soft": "rgba(79, 70, 229, 0.10)",
      "--copilot-accent-border": "rgba(79, 70, 229, 0.30)",
      "--hl-line": "rgba(220, 38, 38, 0.08)",
      "--hover": "rgba(24, 24, 27, 0.055)",
      "--st-one": "#15803d",
      "--st-zero": "#2563eb",
      "--st-cex": "#dc2626",
      "--st-z": "#b45309",
      "--st-error": "#dc2626",
      "--st-covered": "#2563eb",
      "--wave-bg": "#ffffff",
      "--wave-row-alt": "#fafafa",
      "--wave-row-cone": "rgba(220, 38, 38, 0.08)",
      "--wave-ruler-bg": "#f6f6f7",
      "--wave-grid": "rgba(0, 0, 0, 0.055)",
      "--wave-border": "#d4d4d8",
      "--wave-text": "#18181b",
      "--wave-muted": "#71717a",
      "--wave-one": "#15803d",
      "--wave-zero": "#18181b",
      "--wave-x": "#dc2626",
      "--wave-x-fill": "rgba(220, 38, 38, 0.09)",
      "--wave-z": "#b45309",
      "--wave-z-fill": "rgba(180, 83, 9, 0.10)",
      "--wave-bus-fill": "rgba(37, 99, 235, 0.07)",
      "--wave-bus-stroke": "#2563eb",
      "--wave-c1": "#18181b",
      "--wave-c2": "#4f46e5",
      "--wave-ann-err": "#dc2626",
      "--wave-ann-warn": "#b45309",
      "--wave-ann-info": "#4f46e5",
    },
  },
  {
    id: "graphite-mono-dark",
    label: "Graphite Mono Dark",
    shortLabel: "Graphite Dark",
    colorScheme: "dark",
    tokens: {
      "--bg": "#16181c",
      "--chrome": "#111214",
      "--sidebar": "#111214",
      "--surface": "#16181c",
      "--surface-2": "#131417",
      "--elevated": "#1e2026",
      "--cmd-bg": "rgba(255, 255, 255, 0.065)",
      "--border": "#25272e",
      "--border-strong": "#363942",
      "--text": "#f4f4f5",
      "--text-2": "#d4d4d8",
      "--muted": "#8e9199",
      "--accent": "#e4e4e7",
      "--accent-soft": "rgba(228, 228, 231, 0.12)",
      "--accent-ink": "#111214",
      "--copilot-accent": "#818cf8",
      "--copilot-accent-soft": "rgba(129, 140, 248, 0.16)",
      "--copilot-accent-border": "rgba(129, 140, 248, 0.42)",
      "--hl-line": "rgba(251, 113, 133, 0.13)",
      "--hover": "rgba(255, 255, 255, 0.06)",
      "--st-one": "#4ade80",
      "--st-zero": "#60a5fa",
      "--st-cex": "#fb7185",
      "--st-z": "#fbbf24",
      "--st-error": "#fb7185",
      "--st-covered": "#60a5fa",
      "--wave-bg": "#16181c",
      "--wave-row-alt": "#1a1c21",
      "--wave-row-cone": "rgba(251, 113, 133, 0.13)",
      "--wave-ruler-bg": "#111214",
      "--wave-grid": "rgba(255, 255, 255, 0.055)",
      "--wave-border": "#363942",
      "--wave-text": "#f4f4f5",
      "--wave-muted": "#8e9199",
      "--wave-one": "#4ade80",
      "--wave-zero": "#94a3b8",
      "--wave-x": "#fb7185",
      "--wave-x-fill": "rgba(251, 113, 133, 0.16)",
      "--wave-z": "#fbbf24",
      "--wave-z-fill": "rgba(251, 191, 36, 0.14)",
      "--wave-bus-fill": "rgba(96, 165, 250, 0.12)",
      "--wave-bus-stroke": "#60a5fa",
      "--wave-c1": "#f4f4f5",
      "--wave-c2": "#818cf8",
      "--wave-ann-err": "#fb7185",
      "--wave-ann-warn": "#fbbf24",
      "--wave-ann-info": "#818cf8",
    },
  },
  {
    id: "apple-calendar-light",
    label: "Apple Calendar Light",
    shortLabel: "Calendar Light",
    colorScheme: "light",
    tokens: {
      "--bg": "#ffffff",
      "--chrome": "#f5f5f7",
      "--sidebar": "#f5f5f7",
      "--surface": "#ffffff",
      "--surface-2": "#f5f5f7",
      "--elevated": "#ffffff",
      "--cmd-bg": "rgba(0, 0, 0, 0.045)",
      "--border": "#e5e5ea",
      "--border-strong": "#d1d1d6",
      "--text": "#1d1d1f",
      "--text-2": "#48484a",
      "--muted": "#6e6e73",
      "--accent": "#ff3b30",
      "--accent-soft": "rgba(255, 59, 48, 0.12)",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#5856d6",
      "--copilot-accent-soft": "rgba(88, 86, 214, 0.12)",
      "--copilot-accent-border": "rgba(88, 86, 214, 0.34)",
      "--hl-line": "rgba(255, 59, 48, 0.10)",
      "--hover": "rgba(29, 29, 31, 0.05)",
      "--st-one": "#34c759",
      "--st-zero": "#007aff",
      "--st-cex": "#ff3b30",
      "--st-z": "#30b0c7",
      "--st-error": "#ff3b30",
      "--st-covered": "#007aff",
      "--wave-bg": "#ffffff",
      "--wave-row-alt": "#f9f9fb",
      "--wave-row-cone": "rgba(255, 59, 48, 0.09)",
      "--wave-ruler-bg": "#f5f5f7",
      "--wave-grid": "#e5e5ea",
      "--wave-border": "#d1d1d6",
      "--wave-text": "#1d1d1f",
      "--wave-muted": "#6e6e73",
      "--wave-one": "#34c759",
      "--wave-zero": "#1d1d1f",
      "--wave-x": "#ff3b30",
      "--wave-x-fill": "rgba(255, 59, 48, 0.14)",
      "--wave-z": "#30b0c7",
      "--wave-z-fill": "rgba(48, 176, 199, 0.14)",
      "--wave-bus-fill": "rgba(0, 122, 255, 0.09)",
      "--wave-bus-stroke": "#007aff",
      "--wave-c1": "#ff3b30",
      "--wave-c2": "#007aff",
      "--wave-ann-err": "#ff3b30",
      "--wave-ann-warn": "#ff9500",
      "--wave-ann-info": "#007aff",
    },
  },
  {
    id: "apple-calendar-dark",
    label: "Apple Calendar Dark",
    shortLabel: "Calendar Dark",
    colorScheme: "dark",
    tokens: {
      "--bg": "#1c1c1e",
      "--chrome": "#2c2c2e",
      "--sidebar": "#232325",
      "--surface": "#1c1c1e",
      "--surface-2": "#2c2c2e",
      "--elevated": "#323235",
      "--cmd-bg": "rgba(255, 255, 255, 0.07)",
      "--border": "#38383a",
      "--border-strong": "#48484a",
      "--text": "#f5f5f7",
      "--text-2": "#d1d1d6",
      "--muted": "#98989d",
      "--accent": "#ff453a",
      "--accent-soft": "rgba(255, 69, 58, 0.18)",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#7a78f0",
      "--copilot-accent-soft": "rgba(88, 86, 214, 0.22)",
      "--copilot-accent-border": "rgba(122, 120, 240, 0.45)",
      "--hl-line": "rgba(255, 69, 58, 0.18)",
      "--hover": "rgba(255, 255, 255, 0.06)",
      "--st-one": "#30d158",
      "--st-zero": "#0a84ff",
      "--st-cex": "#ff453a",
      "--st-z": "#64d2ff",
      "--st-error": "#ff453a",
      "--st-covered": "#0a84ff",
      "--wave-bg": "#1c1c1e",
      "--wave-row-alt": "#242426",
      "--wave-row-cone": "rgba(255, 69, 58, 0.14)",
      "--wave-ruler-bg": "#2c2c2e",
      "--wave-grid": "#38383a",
      "--wave-border": "#48484a",
      "--wave-text": "#f5f5f7",
      "--wave-muted": "#98989d",
      "--wave-one": "#30d158",
      "--wave-zero": "#64d2ff",
      "--wave-x": "#ff453a",
      "--wave-x-fill": "rgba(255, 69, 58, 0.24)",
      "--wave-z": "#ffd60a",
      "--wave-z-fill": "rgba(255, 214, 10, 0.18)",
      "--wave-bus-fill": "rgba(10, 132, 255, 0.16)",
      "--wave-bus-stroke": "#0a84ff",
      "--wave-c1": "#ff453a",
      "--wave-c2": "#0a84ff",
      "--wave-ann-err": "#ff453a",
      "--wave-ann-warn": "#ffd60a",
      "--wave-ann-info": "#0a84ff",
    },
  },
  {
    id: "silicon-dark",
    label: "Silicon Dark",
    shortLabel: "Silicon Dark",
    colorScheme: "dark",
    tokens: {
      "--bg": "#1e1e1c",
      "--chrome": "#232321",
      "--sidebar": "#1f1f1d",
      "--surface": "#1b1b19",
      "--surface-2": "#2a2a27",
      "--elevated": "#2d2d29",
      "--cmd-bg": "rgba(255, 255, 255, 0.065)",
      "--border": "#353430",
      "--border-strong": "#46443e",
      "--text": "#e6e3dc",
      "--text-2": "#c3c0b6",
      "--muted": "#9c988d",
      "--accent": "#5fb3ab",
      "--accent-soft": "#263735",
      "--accent-ink": "#161614",
      "--copilot-accent": "#7a78f0",
      "--copilot-accent-soft": "rgba(88, 86, 214, 0.20)",
      "--copilot-accent-border": "rgba(122, 120, 240, 0.44)",
      "--hl-line": "#3a3322",
      "--hover": "rgba(255, 255, 255, 0.05)",
      "--st-one": "#5dbb82",
      "--st-zero": "#56b2f0",
      "--st-cex": "#f08a5d",
      "--st-z": "#e0ae4a",
      "--st-error": "#f2766b",
      "--st-covered": "#8fa8f0",
      "--wave-bg": "#171715",
      "--wave-row-alt": "#1c1c1a",
      "--wave-row-cone": "rgba(95, 179, 171, 0.13)",
      "--wave-ruler-bg": "#232321",
      "--wave-grid": "#2c2b28",
      "--wave-border": "#353430",
      "--wave-text": "#e6e3dc",
      "--wave-muted": "#9c988d",
      "--wave-one": "#5dbb82",
      "--wave-zero": "#56b2f0",
      "--wave-x": "#f2766b",
      "--wave-x-fill": "rgba(242, 118, 107, 0.22)",
      "--wave-z": "#e0ae4a",
      "--wave-z-fill": "rgba(224, 174, 74, 0.16)",
      "--wave-bus-fill": "rgba(95, 179, 171, 0.14)",
      "--wave-bus-stroke": "#5fb3ab",
      "--wave-c1": "#f5c542",
      "--wave-c2": "#56b2f0",
      "--wave-ann-err": "#f2766b",
      "--wave-ann-warn": "#e0ae4a",
      "--wave-ann-info": "#5fb3ab",
    },
  },
  {
    id: "high-contrast",
    label: "High Contrast Light",
    shortLabel: "High Contrast",
    colorScheme: "light",
    tokens: {
      "--bg": "#ffffff",
      "--chrome": "#f0f0f2",
      "--sidebar": "#f0f0f2",
      "--surface": "#ffffff",
      "--surface-2": "#f2f2f5",
      "--elevated": "#ffffff",
      "--cmd-bg": "rgba(0, 0, 0, 0.06)",
      "--border": "#9a9aa0",
      "--border-strong": "#44444a",
      "--text": "#000000",
      "--text-2": "#1c1c1e",
      "--muted": "#3a3a3c",
      "--accent": "#d0021b",
      "--accent-soft": "rgba(208, 2, 27, 0.14)",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#4338ca",
      "--copilot-accent-soft": "rgba(67, 56, 202, 0.14)",
      "--copilot-accent-border": "#4338ca",
      "--hl-line": "#fff2b2",
      "--hover": "rgba(0, 0, 0, 0.08)",
      "--st-one": "#007a33",
      "--st-zero": "#0044cc",
      "--st-cex": "#d0021b",
      "--st-z": "#006b8f",
      "--st-error": "#d0021b",
      "--st-covered": "#0044cc",
      "--wave-bg": "#ffffff",
      "--wave-row-alt": "#f4f4f7",
      "--wave-row-cone": "rgba(208, 2, 27, 0.12)",
      "--wave-ruler-bg": "#ececf0",
      "--wave-grid": "#c8c8ce",
      "--wave-border": "#44444a",
      "--wave-text": "#000000",
      "--wave-muted": "#2c2c2e",
      "--wave-one": "#007a33",
      "--wave-zero": "#000000",
      "--wave-x": "#d0021b",
      "--wave-x-fill": "rgba(208, 2, 27, 0.20)",
      "--wave-z": "#006b8f",
      "--wave-z-fill": "rgba(0, 107, 143, 0.18)",
      "--wave-bus-fill": "rgba(0, 68, 204, 0.12)",
      "--wave-bus-stroke": "#0044cc",
      "--wave-c1": "#d0021b",
      "--wave-c2": "#0044cc",
      "--wave-ann-err": "#d0021b",
      "--wave-ann-warn": "#994d00",
      "--wave-ann-info": "#0044cc",
    },
  },
  {
    id: "obsidian-eda-dark",
    label: "Obsidian EDA Dark",
    shortLabel: "Obsidian",
    colorScheme: "dark",
    tokens: {
      "--bg": "#14181e",
      "--chrome": "#1a1f27",
      "--sidebar": "#161a21",
      "--surface": "#14181e",
      "--surface-2": "#1d222b",
      "--elevated": "#222833",
      "--cmd-bg": "rgba(255, 255, 255, 0.07)",
      "--border": "#2a313e",
      "--border-strong": "#3b4454",
      "--text": "#e6edf3",
      "--text-2": "#b8c2cc",
      "--muted": "#7d8795",
      "--accent": "#38bdf8",
      "--accent-soft": "rgba(56, 189, 248, 0.14)",
      "--accent-ink": "#081018",
      "--copilot-accent": "#818cf8",
      "--copilot-accent-soft": "rgba(129, 140, 248, 0.16)",
      "--copilot-accent-border": "rgba(129, 140, 248, 0.44)",
      "--hl-line": "rgba(244, 63, 94, 0.15)",
      "--hover": "rgba(255, 255, 255, 0.065)",
      "--st-one": "#22e559",
      "--st-zero": "#38bdf8",
      "--st-cex": "#f43f5e",
      "--st-z": "#f59e0b",
      "--st-error": "#f43f5e",
      "--st-covered": "#22d3ee",
      "--wave-bg": "#080a0d",
      "--wave-row-alt": "#0d1117",
      "--wave-row-cone": "rgba(244, 63, 94, 0.14)",
      "--wave-ruler-bg": "#11151b",
      "--wave-grid": "rgba(148, 163, 184, 0.18)",
      "--wave-border": "#333c4a",
      "--wave-text": "#f1f5f9",
      "--wave-muted": "#8b95a5",
      "--wave-one": "#22e559",
      "--wave-zero": "#38bdf8",
      "--wave-x": "#f43f5e",
      "--wave-x-fill": "rgba(244, 63, 94, 0.22)",
      "--wave-z": "#f59e0b",
      "--wave-z-fill": "rgba(245, 158, 11, 0.18)",
      "--wave-bus-fill": "rgba(34, 211, 238, 0.14)",
      "--wave-bus-stroke": "#22d3ee",
      "--wave-c1": "#facc15",
      "--wave-c2": "#ec4899",
      "--wave-ann-err": "#f43f5e",
      "--wave-ann-warn": "#facc15",
      "--wave-ann-info": "#818cf8",
      "--wave-group-bg": "#151a22",
      "--wave-group-accent": "#facc15",
      "--schem-bg": "#080a0d",
      "--schem-grid": "rgba(148, 163, 184, 0.24)",
      "--schem-card-bg": "#14181e",
      "--schem-card-surface-2": "#1d222b",
      "--schem-text": "#f1f5f9",
      "--schem-text-2": "#cbd5e1",
      "--schem-muted": "#8b95a5",
      "--schem-divider": "#2a313e",
    },
  },
  {
    id: "slate-eda-hybrid",
    label: "Slate EDA Hybrid",
    shortLabel: "Slate Hybrid",
    colorScheme: "light",
    tokens: {
      "--bg": "#f1f5f9",
      "--chrome": "#e2e8f0",
      "--sidebar": "#e9eef4",
      "--surface": "#f8fafc",
      "--surface-2": "#edf2f7",
      "--elevated": "#ffffff",
      "--cmd-bg": "rgba(15, 23, 42, 0.055)",
      "--border": "#cbd5e1",
      "--border-strong": "#94a3b8",
      "--text": "#0f172a",
      "--text-2": "#334155",
      "--muted": "#64748b",
      "--accent": "#0284c7",
      "--accent-soft": "rgba(2, 132, 199, 0.12)",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#4f46e5",
      "--copilot-accent-soft": "rgba(79, 70, 229, 0.12)",
      "--copilot-accent-border": "rgba(79, 70, 229, 0.34)",
      "--hl-line": "rgba(220, 38, 38, 0.09)",
      "--hover": "rgba(15, 23, 42, 0.055)",
      "--st-one": "#15803d",
      "--st-zero": "#0284c7",
      "--st-cex": "#dc2626",
      "--st-z": "#d97706",
      "--st-error": "#dc2626",
      "--st-covered": "#0284c7",
      "--wave-bg": "#080a0d",
      "--wave-row-alt": "#0d1117",
      "--wave-row-cone": "rgba(244, 63, 94, 0.14)",
      "--wave-ruler-bg": "#141920",
      "--wave-grid": "rgba(148, 163, 184, 0.18)",
      "--wave-border": "#334155",
      "--wave-text": "#f1f5f9",
      "--wave-muted": "#94a3b8",
      "--wave-one": "#22e559",
      "--wave-zero": "#38bdf8",
      "--wave-x": "#f43f5e",
      "--wave-x-fill": "rgba(244, 63, 94, 0.22)",
      "--wave-z": "#f59e0b",
      "--wave-z-fill": "rgba(245, 158, 11, 0.18)",
      "--wave-bus-fill": "rgba(34, 211, 238, 0.14)",
      "--wave-bus-stroke": "#22d3ee",
      "--wave-c1": "#facc15",
      "--wave-c2": "#ef4444",
      "--wave-ann-err": "#f43f5e",
      "--wave-ann-warn": "#facc15",
      "--wave-ann-info": "#38bdf8",
      "--wave-group-bg": "#151a22",
      "--wave-group-accent": "#facc15",
      "--schem-bg": "#080a0d",
      "--schem-grid": "rgba(148, 163, 184, 0.24)",
      "--schem-card-bg": "#141920",
      "--schem-card-surface-2": "#1c222c",
      "--schem-text": "#f1f5f9",
      "--schem-text-2": "#cbd5e1",
      "--schem-muted": "#94a3b8",
      "--schem-divider": "#2d3748",
    },
  },
];

const THEME_MAP: Record<ThemeId, StudioTheme> = {
  "archival-lab-light": STUDIO_THEMES[0],
  "archival-lab-dark": STUDIO_THEMES[1],
  "graphite-mono-light": STUDIO_THEMES[2],
  "graphite-mono-dark": STUDIO_THEMES[3],
  "apple-calendar-light": STUDIO_THEMES[4],
  "apple-calendar-dark": STUDIO_THEMES[5],
  "silicon-dark": STUDIO_THEMES[6],
  "high-contrast": STUDIO_THEMES[7],
  "obsidian-eda-dark": STUDIO_THEMES[8],
  "slate-eda-hybrid": STUDIO_THEMES[9],
};

/** Type guard verifying that `value` is a recognized {@link ThemeId}. */
export function isThemeId(value: unknown): value is ThemeId {
  return typeof value === "string" && Object.prototype.hasOwnProperty.call(THEME_MAP, value);
}

/** Looks up a {@link StudioTheme} by ID, falling back to {@link DEFAULT_THEME_ID}. */
export function getThemeById(id: ThemeId): StudioTheme {
  return THEME_MAP[id] ?? THEME_MAP[DEFAULT_THEME_ID];
}

/** Loads the saved theme ID from `localStorage`, defaulting to {@link DEFAULT_THEME_ID}. */
export function loadSavedTheme(): ThemeId {
  if (typeof window === "undefined") return DEFAULT_THEME_ID;
  try {
    const saved = window.localStorage.getItem(THEME_STORAGE_KEY);
    if (isThemeId(saved)) return saved;
  } catch {
    // ignore storage errors
  }
  return DEFAULT_THEME_ID;
}

const ALL_THEME_TOKEN_KEYS: readonly string[] = Array.from(
  new Set(STUDIO_THEMES.flatMap((t) => Object.keys(t.tokens))),
);

/**
 * Applies a theme's CSS custom properties and `data-theme` attribute to
 * `document.documentElement`, optionally persisting the choice to `localStorage`.
 *
 * @param id - Theme preset ID to activate.
 * @param persist - When `true` (default), saves `id` under {@link THEME_STORAGE_KEY}.
 * @returns The applied {@link StudioTheme} object.
 */
export function applyTheme(id: ThemeId, persist = true): StudioTheme {
  const theme = getThemeById(id);
  if (typeof document !== "undefined") {
    const root = document.documentElement;
    root.dataset.theme = theme.id;
    root.style.colorScheme = theme.colorScheme;
    for (const prop of ALL_THEME_TOKEN_KEYS) {
      const val = theme.tokens[prop];
      if (val !== undefined) {
        root.style.setProperty(prop, val);
      } else {
        root.style.removeProperty(prop);
      }
    }
  }
  if (persist && typeof window !== "undefined") {
    try {
      window.localStorage.setItem(THEME_STORAGE_KEY, theme.id);
    } catch {
      // ignore storage errors
    }
  }
  return theme;
}

/**
 * Reads the active waveform canvas color palette from computed CSS custom properties,
 * falling back to static theme token values when running headless.
 *
 * @param themeId - Active theme preset ID used for fallback token lookup.
 * @returns Resolved {@link WaveformPalette} for Canvas2D drawing.
 */
export function readWaveformPalette(themeId: ThemeId): WaveformPalette {
  const fallback = getThemeById(themeId).tokens;
  const computed =
    typeof window !== "undefined" && typeof document !== "undefined"
      ? window.getComputedStyle(document.documentElement)
      : null;

  const pick = (cssVar: string): string => {
    const raw = computed?.getPropertyValue(cssVar).trim();
    return raw || fallback[cssVar] || "#18181b";
  };

  return {
    bg: pick("--wave-bg"),
    rowAlt: pick("--wave-row-alt"),
    rowCone: pick("--wave-row-cone"),
    rulerBg: pick("--wave-ruler-bg"),
    grid: pick("--wave-grid"),
    border: pick("--wave-border"),
    text: pick("--wave-text"),
    muted: pick("--wave-muted"),
    one: pick("--wave-one"),
    zero: pick("--wave-zero"),
    x: pick("--wave-x"),
    xFill: pick("--wave-x-fill"),
    z: pick("--wave-z"),
    zFill: pick("--wave-z-fill"),
    busFill: pick("--wave-bus-fill"),
    busStroke: pick("--wave-bus-stroke"),
    c1: pick("--wave-c1"),
    c2: pick("--wave-c2"),
    annErr: pick("--wave-ann-err"),
    annWarn: pick("--wave-ann-warn"),
    annInfo: pick("--wave-ann-info"),
    groupBg: computed?.getPropertyValue("--wave-group-bg").trim() || fallback["--wave-group-bg"] || pick("--wave-ruler-bg"),
    groupAccent: computed?.getPropertyValue("--wave-group-accent").trim() || fallback["--wave-group-accent"] || pick("--wave-ann-warn"),
  };
}
