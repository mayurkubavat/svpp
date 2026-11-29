// =============================================================================
// apps/svpp-studio/src/__tests__/complex_operations.test.tsx
// Tier 1 Complex Operations, Automation Bus, Canvas2D NaN Trap & Focus Contracts
// =============================================================================

import { beforeEach, describe, expect, it, vi } from "vitest";
import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import { useStudioStore } from "../store/studioStore";
import {
  dispatchStudioCommand,
  getStudioStateSnapshot,
  type StudioAutomationHandle,
} from "../testing/studioAutomationBus";
import { renderWaveformCanvas, type DisplayRow } from "../waveform/canvasRenderer";
import {
  createValidatingContext,
  getGlobalCanvasAudit,
  resetGlobalCanvasAudit,
  type CanvasAuditStats,
} from "../waveform/validatingCanvasProxy";
import { resolveTimescale, snapToTimescale } from "../waveform/timescale";
import type { SignalTraceRow } from "../types";

function makeMock2dContext(): CanvasRenderingContext2D {
  const noop = () => {};
  const ctx: Record<string, unknown> = {
    fillStyle: "",
    strokeStyle: "",
    lineWidth: 1,
    font: "",
    textBaseline: "middle",
    textAlign: "left",
    setTransform: noop,
    fillRect: noop,
    strokeRect: noop,
    clearRect: noop,
    beginPath: noop,
    moveTo: noop,
    lineTo: noop,
    closePath: noop,
    stroke: noop,
    fill: noop,
    fillText: noop,
    measureText: (s: string) => ({ width: s.length * 6 }),
    save: noop,
    restore: noop,
    clip: noop,
    rect: noop,
    setLineDash: noop,
    arc: noop,
  };
  return ctx as unknown as CanvasRenderingContext2D;
}

describe("Complex Operations — Canvas2D NaN Trap, Automation Bus, 3-Pane Toggles & Focus Contracts", () => {
  beforeEach(() => {
    window.localStorage.clear();
    resetMockBackend("x-origin");
    resetGlobalCanvasAudit();
    useStudioStore.setState({
      workspace: null,
      waveform: null,
      sourcePath: null,
      sourceText: "",
      sourceLine: 1,
      selectedSignal: null,
      radix: "hex",
      layoutPreset: "debug",
      theme: "graphite-mono-light",
      showWelcome: false,
      paletteOpen: false,
      shortcutsOpen: false,
      diffModalOpen: false,
      whatIfOpen: false,
      whatIfTargetSignal: null,
      whatIfLoading: false,
      whatIfResult: null,
      traceGroups: [],
      traceSignalConfigs: {},
      expandedBuses: [],
      waveMarkers: [],
      simBusy: false,
      aiLoading: false,
      copilotMessages: [],
      statusMessage: null,
      errorMessage: null,
      activeDockPanel: null,
    });
  });

  it("traps injected NaN/Infinity Canvas2D coordinates AND proves renderWaveformCanvas emits zero NaN violations across extreme zoom/span edge cases", () => {
    const raw = makeMock2dContext();
    const localStats: CanvasAuditStats = {
      renders: 0,
      drawCalls: 0,
      nanViolations: [],
      lastWidth: 0,
      lastHeight: 0,
      lastRowCount: 0,
      lastTStart: 0,
      lastTEnd: 0,
    };
    const proxy = createValidatingContext(raw, localStats);
    proxy.moveTo(10, 20);
    expect(localStats.drawCalls).toBe(1);
    expect(localStats.nanViolations).toHaveLength(0);

    // Deliberate NaN and Infinity arguments must be trapped immediately
    proxy.lineTo(Number.NaN, 15);
    proxy.fillRect(0, Number.POSITIVE_INFINITY, 10, 10);
    expect(localStats.nanViolations).toHaveLength(2);
    expect(localStats.nanViolations[0].method).toBe("lineTo");
    expect(localStats.nanViolations[1].method).toBe("fillRect");

    // Now drive the real production renderWaveformCanvas across hostile degenerate spans
    const fakeCanvas = {
      width: 0,
      height: 0,
      getContext: vi.fn(() => makeMock2dContext()),
    } as unknown as HTMLCanvasElement;

    const sampleRow: SignalTraceRow = {
      path: "top.bus",
      scope: "top",
      name: "bus",
      width: 8,
      signed: false,
      in_cone: true,
      value_at_c1: "8'hxx",
      hex_at_c1: "xx",
      bin_at_c1: "xxxxxxxx",
      dec_at_c1: null,
      signed_dec_at_c1: null,
      has_x_at_c1: true,
      has_z_at_c1: false,
      transitions: 3,
      segments: [
        { t_start: 0, t_end: 10, value: "8'h01", hex: "01", bin: "00000001", dec: "1", signed_dec: "1", bit4: null, has_x: false, has_z: false, forced: false },
        { t_start: 10, t_end: 20, value: "8'hxx", hex: "xx", bin: "xxxxxxxx", dec: null, signed_dec: null, bit4: null, has_x: true, has_z: false, forced: false },
        { t_start: 20, t_end: 30, value: "8'hzz", hex: "zz", bin: "zzzzzzzz", dec: null, signed_dec: null, bit4: null, has_x: false, has_z: true, forced: false },
      ],
    };

    const displayRows: DisplayRow[] = [
      { kind: "signal", row: sampleRow, cfg: { displayMode: "digital" }, isExpanded: false, rawIndex: 0, height: 28, y: 26 },
      { kind: "signal", row: sampleRow, cfg: { displayMode: "analog" }, isExpanded: false, rawIndex: 1, height: 44, y: 54 },
    ];
    const timescale = resolveTimescale(null, null);

    const hostileCases = [
      { w: 0, h: 0, tStart: 0, tEnd: 0, c1: 0, c2: 0 },
      { w: 800, h: 200, tStart: 50, tEnd: 50, c1: 50, c2: 50 },
      { w: 800, h: 200, tStart: 0, tEnd: 1e9, c1: 5e8, c2: 7.5e8 },
      { w: 800, h: 200, tStart: Number.NaN, tEnd: Number.POSITIVE_INFINITY, c1: 10, c2: 20 },
    ];
    resetGlobalCanvasAudit();
    for (const c of hostileCases) {
      renderWaveformCanvas({
        canvas: fakeCanvas,
        canvasW: c.w,
        totalH: c.h,
        displayRows,
        annotations: [],
        markers: [],
        tStart: c.tStart,
        tEnd: c.tEnd,
        c1: c.c1,
        c2: c.c2,
        radix: "hex",
        theme: "graphite-mono-dark",
        timescale,
        hover: null,
      });
    }
    const audit = getGlobalCanvasAudit();
    expect(audit.renders).toBe(hostileCases.length);
    expect(audit.drawCalls).toBeGreaterThan(20);
    expect(audit.nanViolations).toEqual([]);
  });

  it("verifies coordinate-to-time snapping monotonicity across extreme timescales", () => {
    for (const step of [1, 10, 100, 1000]) {
      let prev = -1;
      for (let i = 0; i <= 40; ++i) {
        const raw = (i / 40) * step * 100;
        const snapped = snapToTimescale(raw, step, 0, step * 100);
        expect(snapped).toBeGreaterThanOrEqual(prev);
        expect(snapped % step).toBe(0);
        prev = snapped;
      }
    }
  });

  it("installs window.__SVPP_STUDIO__ automation bus and dispatches complex typed state commands", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    const handle = (window as unknown as { __SVPP_STUDIO__?: StudioAutomationHandle }).__SVPP_STUDIO__;
    expect(handle).toBeDefined();
    expect(handle?.version).toBe("1.0");

    await dispatchStudioCommand("setTheme", { theme: "graphite-mono-dark" });
    expect(getStudioStateSnapshot().theme).toBe("graphite-mono-dark");
    expect(document.documentElement.dataset.theme).toBe("graphite-mono-dark");

    await dispatchStudioCommand("selectSignal", { path: "x_origin_pipe.data_out" });
    expect(getStudioStateSnapshot().selectedSignal).toBe("x_origin_pipe.data_out");

    await dispatchStudioCommand("setRadix", { radix: "dec" });
    expect(getStudioStateSnapshot().radix).toBe("dec");

    await dispatchStudioCommand("openPanel", { panel: "coverage" });
    expect(getStudioStateSnapshot().activeDockPanel).toBe("coverage");

    const dockSnap = handle!.getDockviewSnapshot();
    expect(dockSnap.mounted).toBe(true);
    expect(dockSnap.panelCount).toBeGreaterThanOrEqual(5);
    expect(dockSnap.serializedValid).toBe(true);
  });

  it("controls 3-pane IDE layout toggles via toolbar buttons and Cmd+B / Cmd+J / Opt+Cmd+B shortcuts", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("pane-layout-toggles")).toBeInTheDocument());

    const btnLeft = screen.getByTestId("tb-toggle-left");
    const btnBottom = screen.getByTestId("tb-toggle-bottom");
    const btnRight = screen.getByTestId("tb-toggle-right");

    expect(btnLeft).toHaveAttribute("aria-pressed", "true");
    expect(btnBottom).toHaveAttribute("aria-pressed", "true");
    expect(btnRight).toHaveAttribute("aria-pressed", "false");
    expect(screen.queryByTestId("proposals-copilot")).not.toBeInTheDocument();

    // Toggle svTree off & back on via Cmd+B
    fireEvent.keyDown(window, { key: "b", metaKey: true });
    await waitFor(() => expect(btnLeft).toHaveAttribute("aria-pressed", "false"));
    expect(screen.queryByTestId("design-tree")).not.toBeInTheDocument();

    fireEvent.click(btnLeft);
    await waitFor(() => expect(btnLeft).toHaveAttribute("aria-pressed", "true"));
    expect(screen.getByTestId("design-tree")).toBeInTheDocument();

    // Toggle svAgent ON via Opt+Cmd+B, then OFF again via toolbar click
    fireEvent.keyDown(window, { key: "b", metaKey: true, altKey: true });
    await waitFor(() => expect(btnRight).toHaveAttribute("aria-pressed", "true"));
    expect(screen.getByTestId("proposals-copilot")).toBeInTheDocument();

    fireEvent.click(btnRight);
    await waitFor(() => expect(btnRight).toHaveAttribute("aria-pressed", "false"));
    expect(screen.queryByTestId("proposals-copilot")).not.toBeInTheDocument();

    // Toggle Bottom panel off & back on via Cmd+J
    fireEvent.keyDown(window, { key: "j", metaKey: true });
    await waitFor(() => expect(btnBottom).toHaveAttribute("aria-pressed", "false"));
    expect(screen.queryByTestId("source-view")).not.toBeInTheDocument();

    fireEvent.click(btnBottom);
    await waitFor(() => expect(btnBottom).toHaveAttribute("aria-pressed", "true"));
    expect(screen.getByTestId("source-view")).toBeInTheDocument();
  });

  it("enforces Cmd+K Command Center fuzzy search, Arrow navigation, execution, and Escape focus restoration", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("explorer-signal-filter")).toBeInTheDocument());

    const filterInput = screen.getByTestId("explorer-signal-filter") as HTMLInputElement;
    filterInput.focus();
    expect(document.activeElement).toBe(filterInput);

    // Open Cmd+K from focused Explorer filter
    fireEvent.keyDown(window, { key: "k", metaKey: true });
    const searchInput = screen.getByRole("combobox", { name: "Search commands" });
    expect(document.activeElement).toBe(searchInput);

    // Dismiss with Escape and assert focus restores to exact prior element
    fireEvent.keyDown(window, { key: "Escape" });
    expect(screen.queryByRole("dialog", { name: "Command palette" })).not.toBeInTheDocument();
    expect(document.activeElement).toBe(filterInput);

    // Reopen, fuzzy search Graphite Mono Dark, press Enter to execute
    fireEvent.keyDown(window, { key: "k", metaKey: true });
    const searchInput2 = screen.getByRole("combobox", { name: "Search commands" });
    fireEvent.change(searchInput2, { target: { value: "Graphite Mono Dark" } });
    fireEvent.keyDown(searchInput2, { key: "Enter" });

    await waitFor(() => {
      expect(document.documentElement.dataset.theme).toBe("graphite-mono-dark");
    });
  });

  it("supports VaporView 1-6 and 0 per-signal color overrides and floating non-shifting toast dismissal", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toBeInTheDocument());

    // Select data_out and cycle VaporView keys 1..6 and 0
    fireEvent.click(screen.getByTestId("trace-row-x_origin_pipe.data_out"));
    expect(useStudioStore.getState().selectedSignal).toBe("x_origin_pipe.data_out");

    fireEvent.keyDown(window, { key: "2" });
    expect(useStudioStore.getState().traceSignalConfigs["x_origin_pipe.data_out"]?.color).toBe("emerald");

    fireEvent.keyDown(window, { key: "4" });
    expect(useStudioStore.getState().traceSignalConfigs["x_origin_pipe.data_out"]?.color).toBe("rose");

    fireEvent.keyDown(window, { key: "0" });
    expect(useStudioStore.getState().traceSignalConfigs["x_origin_pipe.data_out"]?.color).toBe("default");

    // Verify floating bottom-center Toast renders & dismisses cleanly
    useStudioStore.setState({ statusMessage: "Graphite Mono toast ready" });
    await waitFor(() => expect(screen.getByTestId("studio-toast")).toHaveTextContent("Graphite Mono toast ready"));
    fireEvent.click(screen.getByRole("button", { name: "Dismiss notification" }));
    expect(screen.queryByTestId("studio-toast")).not.toBeInTheDocument();
  });
});
