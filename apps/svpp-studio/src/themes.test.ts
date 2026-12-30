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

describe("SV++ Studio Silicon Slate theme engine", () => {
  beforeEach(() => {
    window.localStorage.clear();
    delete document.documentElement.dataset.theme;
  });

  it("defaults to daylight-hybrid and migrates legacy persisted theme strings cleanly", () => {
    expect(DEFAULT_THEME_ID).toBe("daylight-hybrid");
    expect(loadSavedTheme()).toBe("daylight-hybrid");

    window.localStorage.setItem(THEME_STORAGE_KEY, "nonexistent-preset");
    expect(loadSavedTheme()).toBe("daylight-hybrid");
    expect(isThemeId("nonexistent-preset")).toBe(false);
    expect(isThemeId("daylight-hybrid")).toBe(true);
    expect(isThemeId("workbench-dark")).toBe(true);
    expect(isThemeId("archival-lab-light")).toBe(false);

    window.localStorage.setItem(THEME_STORAGE_KEY, "obsidian-eda-dark");
    expect(loadSavedTheme()).toBe("workbench-dark");

    window.localStorage.setItem(THEME_STORAGE_KEY, "archival-lab-light");
    expect(loadSavedTheme()).toBe("daylight-hybrid");
  });

  it("exposes strictly 2 canonical Silicon Slate modes and persists svpp.theme", () => {
    expect(STUDIO_THEMES.map((t) => t.id)).toEqual([
      "daylight-hybrid",
      "workbench-dark",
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

  it("keeps the waveform & schematic canvas always dark #11151b across both modes", () => {
    applyTheme("daylight-hybrid");
    const dayPal = readWaveformPalette("daylight-hybrid");
    expect(dayPal.bg).toBe("#11151b");
    expect(dayPal.one).toBe("#34d399");
    expect(dayPal.x).toBe("#f43f5e");
    expect(dayPal.z).toBe("#f59e0b");
    expect(dayPal.c1).toBe("#facc15");
    expect(dayPal.busStroke).toBe("#38bdf8");
    expect(getThemeById("daylight-hybrid").colorScheme).toBe("light");

    applyTheme("workbench-dark");
    const darkPal = readWaveformPalette("workbench-dark");
    expect(darkPal.bg).toBe("#11151b");
    expect(darkPal.one).toBe("#34d399");
    expect(darkPal.c1).toBe("#facc15");
    expect(darkPal.busStroke).toBe("#38bdf8");
    expect(getThemeById("workbench-dark").colorScheme).toBe("dark");
  });
});
