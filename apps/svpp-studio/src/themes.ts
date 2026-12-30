// SV++ Studio Theme Engine — Silicon Slate (2 canonical modes via @silicon/workbench-kit).
//
// Strictly 2 color modes:
// - `daylight-hybrid` (default): cool-neutral slate chrome (#EEF1F5) + crisp white
//   RTL/table surfaces (#FFFFFF) + always-dark #11151B Waveform/Cone scope canvas.
// - `workbench-dark`: unified dark slate chrome (#161B22) + identical #11151B scope canvas.
//
// Any legacy persisted `svpp.theme` string migrates deterministically via `resolveThemeMode`.

import {
  DEFAULT_THEME_MODE,
  SILICON_SCOPE_PALETTE,
  applyThemeMode,
  resolveThemeMode,
  toggleThemeMode,
  type ThemeMode,
} from "@silicon/workbench-kit";

/** Identifier of any built-in SV++ workbench color mode (strictly 2 Silicon Slate modes). */
export type ThemeId = ThemeMode;

/** Complete color mode definition with semantic CSS custom property tokens. */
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

/** Default fresh-launch Silicon Slate mode (`"daylight-hybrid"`). */
export const DEFAULT_THEME_ID: ThemeId = DEFAULT_THEME_MODE;
/** `localStorage` key storing the user's selected {@link ThemeId}. */
export const THEME_STORAGE_KEY = "svpp.theme";

/** Mode-invariant always-dark #11151B waveform and cone schematic token block. */
const SHARED_SCOPE_TOKENS: Record<string, string> = {
  "--wave-bg": SILICON_SCOPE_PALETTE.bg,
  "--wave-row-alt": SILICON_SCOPE_PALETTE.rowAlt,
  "--wave-row-cone": SILICON_SCOPE_PALETTE.rowCone,
  "--wave-ruler-bg": SILICON_SCOPE_PALETTE.rulerBg,
  "--wave-grid": SILICON_SCOPE_PALETTE.grid,
  "--wave-border": SILICON_SCOPE_PALETTE.border,
  "--wave-text": SILICON_SCOPE_PALETTE.text,
  "--wave-muted": SILICON_SCOPE_PALETTE.muted,
  "--wave-one": SILICON_SCOPE_PALETTE.one,
  "--wave-zero": SILICON_SCOPE_PALETTE.zero,
  "--wave-x": SILICON_SCOPE_PALETTE.x,
  "--wave-x-fill": SILICON_SCOPE_PALETTE.xFill,
  "--wave-z": SILICON_SCOPE_PALETTE.z,
  "--wave-z-fill": SILICON_SCOPE_PALETTE.zFill,
  "--wave-bus-fill": SILICON_SCOPE_PALETTE.busFill,
  "--wave-bus-stroke": SILICON_SCOPE_PALETTE.busStroke,
  "--wave-c1": SILICON_SCOPE_PALETTE.c1,
  "--wave-c2": SILICON_SCOPE_PALETTE.c2,
  "--wave-ann-err": SILICON_SCOPE_PALETTE.annErr,
  "--wave-ann-warn": SILICON_SCOPE_PALETTE.annWarn,
  "--wave-ann-info": SILICON_SCOPE_PALETTE.annInfo,
  "--wave-group-bg": SILICON_SCOPE_PALETTE.groupBg,
  "--wave-group-accent": SILICON_SCOPE_PALETTE.groupAccent,
  "--schem-bg": SILICON_SCOPE_PALETTE.bg,
  "--schem-grid": SILICON_SCOPE_PALETTE.grid,
  "--schem-card-bg": SILICON_SCOPE_PALETTE.cellBg,
  "--schem-card-surface-2": SILICON_SCOPE_PALETTE.portBg,
  "--schem-text": SILICON_SCOPE_PALETTE.text,
  "--schem-text-2": "#cbd5e1",
  "--schem-muted": SILICON_SCOPE_PALETTE.muted,
  "--schem-divider": SILICON_SCOPE_PALETTE.border,
};

/** Ordered list of the 2 canonical Silicon Slate modes. */
export const STUDIO_THEMES: readonly StudioTheme[] = [
  {
    id: "daylight-hybrid",
    label: "Silicon Slate Daylight",
    shortLabel: "Daylight",
    colorScheme: "light",
    tokens: {
      "--bg": "#eef1f5",
      "--chrome": "#eef1f5",
      "--sidebar": "#f5f7fa",
      "--surface": "#ffffff",
      "--surface-2": "#f5f7fa",
      "--elevated": "#ffffff",
      "--cmd-bg": "rgba(18, 25, 38, 0.055)",
      "--border": "#d0d7e2",
      "--border-strong": "#b4c0d0",
      "--text": "#121926",
      "--text-2": "#3e4c63",
      "--muted": "#66758c",
      "--accent": "#1d5fd6",
      "--accent-soft": "#dce8fd",
      "--accent-ink": "#ffffff",
      "--copilot-accent": "#1d5fd6",
      "--copilot-accent-soft": "rgba(29, 95, 214, 0.11)",
      "--copilot-accent-border": "rgba(29, 95, 214, 0.34)",
      "--hl-line": "#fff2cc",
      "--hover": "rgba(18, 25, 38, 0.05)",
      "--st-one": "#157a46",
      "--st-zero": "#1d5fd6",
      "--st-cex": "#c81e3a",
      "--st-z": "#b4690e",
      "--st-error": "#b91c1c",
      "--st-covered": "#1d5fd6",
      ...SHARED_SCOPE_TOKENS,
    },
  },
  {
    id: "workbench-dark",
    label: "Silicon Slate Dark",
    shortLabel: "Dark",
    colorScheme: "dark",
    tokens: {
      "--bg": "#161b22",
      "--chrome": "#161b22",
      "--sidebar": "#1b212a",
      "--surface": "#1c222b",
      "--surface-2": "#222934",
      "--elevated": "#242c38",
      "--cmd-bg": "rgba(255, 255, 255, 0.07)",
      "--border": "#2a3340",
      "--border-strong": "#3c485b",
      "--text": "#e4eaf2",
      "--text-2": "#a7b4c7",
      "--muted": "#8595ab",
      "--accent": "#4c8dff",
      "--accent-soft": "#1f324d",
      "--accent-ink": "#0b111c",
      "--copilot-accent": "#4c8dff",
      "--copilot-accent-soft": "rgba(76, 141, 255, 0.16)",
      "--copilot-accent-border": "rgba(76, 141, 255, 0.42)",
      "--hl-line": "#2e2a1b",
      "--hover": "rgba(255, 255, 255, 0.055)",
      "--st-one": "#34d399",
      "--st-zero": "#60a5fa",
      "--st-cex": "#f87171",
      "--st-z": "#fbbf24",
      "--st-error": "#fb7185",
      "--st-covered": "#60a5fa",
      ...SHARED_SCOPE_TOKENS,
    },
  },
];

const THEME_MAP: Record<ThemeId, StudioTheme> = {
  "daylight-hybrid": STUDIO_THEMES[0],
  "workbench-dark": STUDIO_THEMES[1],
};

/** Type guard verifying that `value` is one of the 2 canonical {@link ThemeId} modes. */
export function isThemeId(value: unknown): value is ThemeId {
  return typeof value === "string" && Object.prototype.hasOwnProperty.call(THEME_MAP, value);
}

/** Looks up a {@link StudioTheme} by ID (normalizing legacy IDs cleanly). */
export function getThemeById(id: string): StudioTheme {
  const canonical = resolveThemeMode(id);
  return THEME_MAP[canonical];
}

/** Loads the saved theme ID from `localStorage`, migrating any legacy preset to Silicon Slate. */
export function loadSavedTheme(): ThemeId {
  if (typeof window === "undefined") return DEFAULT_THEME_ID;
  try {
    const saved = window.localStorage.getItem(THEME_STORAGE_KEY);
    if (!saved) return DEFAULT_THEME_ID;
    return resolveThemeMode(saved);
  } catch {
    return DEFAULT_THEME_ID;
  }
}

/** Toggle between `daylight-hybrid` and `workbench-dark`. */
export function nextThemeId(current: ThemeId): ThemeId {
  return toggleThemeMode(resolveThemeMode(current));
}

const ALL_THEME_TOKEN_KEYS: readonly string[] = Array.from(
  new Set(STUDIO_THEMES.flatMap((t) => Object.keys(t.tokens))),
);

/**
 * Applies a Silicon Slate mode's CSS custom properties and `data-theme` attribute to
 * `document.documentElement`, optionally persisting the choice to `localStorage`.
 *
 * @param id - Mode ID to activate (legacy IDs are normalized automatically).
 * @param persist - When `true` (default), saves the canonical ID under {@link THEME_STORAGE_KEY}.
 * @returns The applied {@link StudioTheme} object.
 */
export function applyTheme(id: string, persist = true): StudioTheme {
  const theme = getThemeById(id);
  if (typeof document !== "undefined") {
    const root = document.documentElement;
    applyThemeMode(theme.id, root);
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
 * falling back to the mode-invariant `#11151B` {@link SILICON_SCOPE_PALETTE}.
 *
 * @param themeId - Active mode ID (palette is invariant across both modes).
 * @returns Resolved {@link WaveformPalette} for Canvas2D drawing.
 */
export function readWaveformPalette(themeId: ThemeId): WaveformPalette {
  const fallback = getThemeById(themeId).tokens;
  const computed =
    typeof window !== "undefined" && typeof document !== "undefined"
      ? window.getComputedStyle(document.documentElement)
      : null;

  const pick = (cssVar: string, def: string): string => {
    const raw = computed?.getPropertyValue(cssVar).trim();
    return raw || fallback[cssVar] || def;
  };

  return {
    bg: pick("--wave-bg", SILICON_SCOPE_PALETTE.bg),
    rowAlt: pick("--wave-row-alt", SILICON_SCOPE_PALETTE.rowAlt),
    rowCone: pick("--wave-row-cone", SILICON_SCOPE_PALETTE.rowCone),
    rulerBg: pick("--wave-ruler-bg", SILICON_SCOPE_PALETTE.rulerBg),
    grid: pick("--wave-grid", SILICON_SCOPE_PALETTE.grid),
    border: pick("--wave-border", SILICON_SCOPE_PALETTE.border),
    text: pick("--wave-text", SILICON_SCOPE_PALETTE.text),
    muted: pick("--wave-muted", SILICON_SCOPE_PALETTE.muted),
    one: pick("--wave-one", SILICON_SCOPE_PALETTE.one),
    zero: pick("--wave-zero", SILICON_SCOPE_PALETTE.zero),
    x: pick("--wave-x", SILICON_SCOPE_PALETTE.x),
    xFill: pick("--wave-x-fill", SILICON_SCOPE_PALETTE.xFill),
    z: pick("--wave-z", SILICON_SCOPE_PALETTE.z),
    zFill: pick("--wave-z-fill", SILICON_SCOPE_PALETTE.zFill),
    busFill: pick("--wave-bus-fill", SILICON_SCOPE_PALETTE.busFill),
    busStroke: pick("--wave-bus-stroke", SILICON_SCOPE_PALETTE.busStroke),
    c1: pick("--wave-c1", SILICON_SCOPE_PALETTE.c1),
    c2: pick("--wave-c2", SILICON_SCOPE_PALETTE.c2),
    annErr: pick("--wave-ann-err", SILICON_SCOPE_PALETTE.annErr),
    annWarn: pick("--wave-ann-warn", SILICON_SCOPE_PALETTE.annWarn),
    annInfo: pick("--wave-ann-info", SILICON_SCOPE_PALETTE.annInfo),
    groupBg: pick("--wave-group-bg", SILICON_SCOPE_PALETTE.groupBg),
    groupAccent: pick("--wave-group-accent", SILICON_SCOPE_PALETTE.groupAccent),
  };
}
