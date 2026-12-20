import { beforeEach, describe, expect, it } from "vitest";
import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import { useStudioStore } from "../store/studioStore";
import { applyTheme, readWaveformPalette } from "../themes";

describe("Warm Archival Lab theme, Debug Story Strip & Focus Modes", () => {
  beforeEach(() => {
    window.localStorage.clear();
    resetMockBackend("x-origin");
    useStudioStore.setState({
      workspace: null,
      waveform: null,
      sourcePath: null,
      sourceText: "",
      sourceLine: 1,
      selectedSignal: null,
      radix: "hex",
      layoutPreset: "debug",
      focusMode: "debug",
      theme: "archival-lab-light",
      showWelcome: false,
      paletteOpen: false,
      shortcutsOpen: false,
      diffModalOpen: false,
      whatIfOpen: false,
      whatIfTargetSignal: null,
      whatIfLoading: false,
      whatIfResult: null,
      simBusy: false,
      aiLoading: false,
      copilotMessages: [],
      statusMessage: null,
      errorMessage: null,
      activeDockPanel: null,
    });
  });

  it("exposes Warm Archival Lab light & dark palettes matching the Silicon Suite tokens", () => {
    applyTheme("archival-lab-light");
    const light = readWaveformPalette("archival-lab-light");
    expect(document.documentElement.dataset.theme).toBe("archival-lab-light");
    expect(document.documentElement.style.getPropertyValue("--bg")).toBe("#f6f5f1");
    expect(document.documentElement.style.getPropertyValue("--accent")).toBe("#1d5f5b");
    expect(light.bg).toBe("#fdfcfa");
    expect(light.one).toBe("#2f7a4c");
    expect(light.x).toBe("#b4471b");
    expect(light.z).toBe("#9a6700");

    applyTheme("archival-lab-dark");
    const dark = readWaveformPalette("archival-lab-dark");
    expect(document.documentElement.dataset.theme).toBe("archival-lab-dark");
    expect(document.documentElement.style.getPropertyValue("--bg")).toBe("#1e1e1c");
    expect(document.documentElement.style.getPropertyValue("--accent")).toBe("#5fb3ab");
    expect(dark.bg).toBe("#171715");
    expect(dark.one).toBe("#5dbb82");
    expect(dark.x).toBe("#f08a5d");
  });

  it("switches Focus Modes (Debug, UVM, Signoff, What-If) via rail, persists, and updates Debug Story Strip", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("debug-story-strip")).toBeInTheDocument());

    expect(screen.getByTestId("story-focus-mode")).toHaveTextContent("Debug Wave");
    expect(screen.getByTestId("focus-mode-debug")).toHaveAttribute("aria-pressed", "true");

    // Switch to UVM & RAL Focus Mode
    fireEvent.click(screen.getByTestId("focus-mode-uvm"));
    expect(screen.getByTestId("focus-mode-uvm")).toHaveAttribute("aria-pressed", "true");
    expect(screen.getByTestId("story-focus-mode")).toHaveTextContent("UVM & RAL");
    expect(screen.getByTestId("dockview-workspace")).toHaveAttribute("data-preset", "uvm");
    expect(window.localStorage.getItem("svpp.focusMode")).toBe("uvm");

    // Switch to Signoff Focus Mode
    fireEvent.click(screen.getByTestId("focus-mode-signoff"));
    expect(screen.getByTestId("focus-mode-signoff")).toHaveAttribute("aria-pressed", "true");
    expect(screen.getByTestId("story-focus-mode")).toHaveTextContent("Signoff");
    expect(screen.getByTestId("dockview-workspace")).toHaveAttribute("data-preset", "signoff");

    // Switch to What-If Focus Mode via Alt+4 keyboard shortcut
    fireEvent.keyDown(window, { key: "4", altKey: true });
    expect(screen.getByTestId("focus-mode-whatif")).toHaveAttribute("aria-pressed", "true");
    expect(screen.getByTestId("story-focus-mode")).toHaveTextContent("What-If & Replay");
    expect(screen.getByTestId("dockview-workspace")).toHaveAttribute("data-preset", "whatif");

    // Return to Debug Wave via Alt+1
    fireEvent.keyDown(window, { key: "1", altKey: true });
    expect(screen.getByTestId("focus-mode-debug")).toHaveAttribute("aria-pressed", "true");
    expect(screen.getByTestId("dockview-workspace")).toHaveAttribute("data-preset", "debug");
  });
});
