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

  it("defaults to apple-calendar-light when localStorage is empty or invalid", () => {
    expect(DEFAULT_THEME_ID).toBe("apple-calendar-light");
    expect(loadSavedTheme()).toBe("apple-calendar-light");

    window.localStorage.setItem(THEME_STORAGE_KEY, "nonexistent-preset");
    expect(loadSavedTheme()).toBe("apple-calendar-light");
    expect(isThemeId("nonexistent-preset")).toBe(false);
    expect(isThemeId("apple-calendar-light")).toBe(true);
  });

  it("applies dataset.theme, CSS custom properties, and persists svpp.theme across all 4 presets", () => {
    expect(STUDIO_THEMES.map((t) => t.id)).toEqual([
      "apple-calendar-light",
      "apple-calendar-dark",
      "silicon-dark",
      "high-contrast",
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
    }
  });

  it("resolves Apple Calendar Light and dark waveform canvas palettes directly from CSS tokens", () => {
    applyTheme("apple-calendar-light");
    const lightPal = readWaveformPalette("apple-calendar-light");
    expect(lightPal.bg).toBe("#ffffff");
    expect(lightPal.c1).toBe("#ff3b30");
    expect(lightPal.one).toBe("#34c759");
    expect(lightPal.busStroke).toBe("#007aff");

    applyTheme("apple-calendar-dark");
    const darkPal = readWaveformPalette("apple-calendar-dark");
    expect(darkPal.bg).toBe("#1c1c1e");
    expect(darkPal.c1).toBe("#ff453a");
    expect(getThemeById("apple-calendar-dark").colorScheme).toBe("dark");
  });
});
