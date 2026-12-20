import { beforeEach, describe, expect, it } from "vitest";
import {
  applyTheme,
  DEFAULT_THEME_ID,
  getThemeById,
  isThemeId,
  loadSavedTheme,
  readWaveformPalette,
  STUDIO_THEMES,
  THEME_STORAGE_KEY,
} from "./themes";

describe("SV++ Studio swappable theme engine", () => {
  beforeEach(() => {
    window.localStorage.clear();
    delete document.documentElement.dataset.theme;
  });

  it("defaults to archival-lab-light when localStorage is empty or invalid", () => {
    expect(DEFAULT_THEME_ID).toBe("archival-lab-light");
    expect(loadSavedTheme()).toBe("archival-lab-light");

    window.localStorage.setItem(THEME_STORAGE_KEY, "nonexistent-preset");
    expect(loadSavedTheme()).toBe("archival-lab-light");
    expect(isThemeId("nonexistent-preset")).toBe(false);
    expect(isThemeId("archival-lab-light")).toBe(true);
    expect(isThemeId("archival-lab-dark")).toBe(true);
    expect(isThemeId("graphite-mono-light")).toBe(true);
    expect(isThemeId("graphite-mono-dark")).toBe(true);
  });

  it("applies dataset.theme, CSS custom properties, and persists svpp.theme across all 10 presets", () => {
    expect(STUDIO_THEMES.map((t) => t.id)).toEqual([
      "archival-lab-light",
      "archival-lab-dark",
      "graphite-mono-light",
      "graphite-mono-dark",
      "apple-calendar-light",
      "apple-calendar-dark",
      "silicon-dark",
      "high-contrast",
      "obsidian-eda-dark",
      "slate-eda-hybrid",
    ]);

    for (const preset of STUDIO_THEMES) {
      const applied = applyTheme(preset.id);
      expect(applied.id).toBe(preset.id);
      expect(document.documentElement.dataset.theme).toBe(preset.id);
      expect(document.documentElement.style.colorScheme).toBe(preset.colorScheme);
      expect(window.localStorage.getItem(THEME_STORAGE_KEY)).toBe(preset.id);
      expect(loadSavedTheme()).toBe(preset.id);
      expect(document.documentElement.style.getPropertyValue("--accent")).toBe(
        preset.tokens["--accent"],
      );
      expect(document.documentElement.style.getPropertyValue("--bg")).toBe(preset.tokens["--bg"]);
      expect(document.documentElement.style.getPropertyValue("--sidebar")).toBe(
        preset.tokens["--sidebar"],
      );
    }
  });

  it("resolves Graphite Mono Light and Dark waveform canvas palettes directly from CSS tokens", () => {
    applyTheme("graphite-mono-light");
    const lightPal = readWaveformPalette("graphite-mono-light");
    expect(lightPal.bg).toBe("#ffffff");
    expect(lightPal.c1).toBe("#18181b");
    expect(lightPal.c2).toBe("#4f46e5");
    expect(lightPal.one).toBe("#15803d");
    expect(lightPal.busStroke).toBe("#2563eb");

    applyTheme("graphite-mono-dark");
    const darkPal = readWaveformPalette("graphite-mono-dark");
    expect(darkPal.bg).toBe("#16181c");
    expect(darkPal.c1).toBe("#f4f4f5");
    expect(darkPal.c2).toBe("#818cf8");
    expect(darkPal.one).toBe("#4ade80");
    expect(getThemeById("graphite-mono-dark").colorScheme).toBe("dark");

    applyTheme("obsidian-eda-dark");
    const edaDarkPal = readWaveformPalette("obsidian-eda-dark");
    expect(edaDarkPal.bg).toBe("#080a0d");
    expect(edaDarkPal.one).toBe("#22e559");
    expect(edaDarkPal.c1).toBe("#facc15");
    expect(edaDarkPal.groupAccent).toBe("#facc15");
    expect(getThemeById("obsidian-eda-dark").colorScheme).toBe("dark");

    applyTheme("slate-eda-hybrid");
    const edaHybridPal = readWaveformPalette("slate-eda-hybrid");
    expect(edaHybridPal.bg).toBe("#080a0d");
    expect(edaHybridPal.one).toBe("#22e559");
    expect(edaHybridPal.busStroke).toBe("#22d3ee");
    expect(getThemeById("slate-eda-hybrid").colorScheme).toBe("light");

    // Switching back to default light removes EDA-only custom plot overrides
    applyTheme("graphite-mono-light");
    expect(document.documentElement.style.getPropertyValue("--schem-bg")).toBe("");
  });
});
