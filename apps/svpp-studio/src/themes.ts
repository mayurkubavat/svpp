// Swappable SV++ Studio Theme Engine:
// All visual surfaces (App shell, Dockview, CodeMirror 6, WaveformCanvas,
// ConeSchematic, and Evidence badges) bind to semantic CSS custom properties
// driven by `document.documentElement.dataset.theme` and persisted in
// `localStorage` under `svpp.theme`.

export type ThemeId =
  | "apple-calendar-light"
  | "apple-calendar-dark"
  | "silicon-dark"
  | "high-contrast";

export interface StudioTheme {
  id: ThemeId;
  label: string;
  shortLabel: string;
  colorScheme: "light" | "dark";
  tokens: Record<string, string>;
}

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
}

export const DEFAULT_THEME_ID: ThemeId = "apple-calendar-light";
export const THEME_STORAGE_KEY = "svpp.theme";

export const STUDIO_THEMES: readonly StudioTheme[] = [
  {
    id: "apple-calendar-light",
    label: "Apple Calendar Light",
    shortLabel: "Calendar Light",
    colorScheme: "light",
    tokens: {
      "--bg": "#ffffff",
      "--chrome": "#f5f5f7",
      "--surface": "#ffffff",
      "--surface-2": "#f5f5f7",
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
      "--surface": "#1c1c1e",
      "--surface-2": "#2c2c2e",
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
      "--surface": "#1b1b19",
      "--surface-2": "#2a2a27",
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
      "--surface": "#ffffff",
      "--surface-2": "#f2f2f5",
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
];

const THEME_MAP: Record<ThemeId, StudioTheme> = {
  "apple-calendar-light": STUDIO_THEMES[0],
  "apple-calendar-dark": STUDIO_THEMES[1],
  "silicon-dark": STUDIO_THEMES[2],
  "high-contrast": STUDIO_THEMES[3],
};

export function isThemeId(value: unknown): value is ThemeId {
  return typeof value === "string" && Object.prototype.hasOwnProperty.call(THEME_MAP, value);
}

export function getThemeById(id: ThemeId): StudioTheme {
  return THEME_MAP[id] ?? THEME_MAP[DEFAULT_THEME_ID];
}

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

export function applyTheme(id: ThemeId, persist = true): StudioTheme {
  const theme = getThemeById(id);
  if (typeof document !== "undefined") {
    const root = document.documentElement;
    root.dataset.theme = theme.id;
    root.style.colorScheme = theme.colorScheme;
    for (const [prop, val] of Object.entries(theme.tokens)) {
      root.style.setProperty(prop, val);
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

export function readWaveformPalette(themeId: ThemeId): WaveformPalette {
  const fallback = getThemeById(themeId).tokens;
  const computed =
    typeof window !== "undefined" && typeof document !== "undefined"
      ? window.getComputedStyle(document.documentElement)
      : null;

  const pick = (cssVar: string): string => {
    const raw = computed?.getPropertyValue(cssVar).trim();
    return raw || fallback[cssVar] || "#1d1d1f";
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
  };
}
