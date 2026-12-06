// Comprehensive Layer 1 Vitest Suite for Track 4 VCS / Verdi-Grade Waveform Viewer:
//  1. SV timescale precision quantization (`snapToTimescale`, formatting, frequency, edge snap)
//  2. Left-drag rubber-band zoom (LTR zoom + history stack `[` / `]`) vs RTL drag zoom full
//  3. Single click C1, Shift+Click C2 with Δt & frequency readout
//  4. Named markers CRUD (`M`, button, ruler double-click, rename, delete, click-to-jump) + `.svppw`
//  5. Value / Edge / X-Z search (`==`, `!=`, `rising`, `falling`, `any_edge`, `xz`) + `Tab`/`Shift+Tab`
//  6. Analog Step & Analog Linear scaling + Portal Context Menu (z-index 10000, Octal, Row Height, Why, Source)
//  7. Delta-cycle popover inspection (`wave-delta-btn` -> `wave-delta-popover`)
//  8. Strict ZERO legacy inline row buttons (`C`, `X`, `↑`, `↓`, `×`) & Strict Dockview DnD MIME hygiene

import { beforeEach, describe, expect, it, vi } from "vitest";
import { fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import userEvent from "@testing-library/user-event";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import {
  hasAllowedWaveDndMime,
  DND_SIGNAL_MIME,
  DND_WAVE_TRACE_MIME,
  TraceView,
} from "../components/TraceView";
import { useStudioStore } from "../store/studioStore";
import type { SignalTraceRow, WaveSegment } from "../types";
import {
  computeAnalogScale,
  formatC1Value,
  formatSegValue,
  parseAnalogNumber,
} from "../waveform/formatters";
import {
  createMarker,
  deleteMarker,
  normalizeMarkers,
  renameMarker,
} from "../waveform/markers";
import {
  DEFAULT_TIMESCALE,
  findMagneticEdgeTime,
  formatDeltaAndFreq,
  formatTimeWithUnit,
  niceTimescaleTickStep,
  resolveTimescale,
  snapToTimescale,
} from "../waveform/timescale";
import { findAdjacentTransition, findNextWaveMatch } from "../waveform/waveSearch";

function makeSeg(
  t_start: number,
  t_end: number,
  bin: string,
  hex: string,
  dec: string | null,
  width = 8,
  has_x = false,
  has_z = false,
): WaveSegment {
  return {
    t_start,
    t_end,
    value: width === 1 ? `1'b${bin}` : `${width}'h${hex}`,
    hex,
    bin,
    dec,
    signed_dec: dec,
    bit4: width === 1 ? (has_x ? "X" : has_z ? "Z" : bin === "1" ? "1" : "0") : null,
    has_x,
    has_z,
    forced: false,
  };
}

function makeSampleBusRow(): SignalTraceRow {
  const segments: WaveSegment[] = [
    makeSeg(0, 10, "00000000", "00", "0"),
    makeSeg(10, 25, "00010010", "12", "18"),
    makeSeg(25, 40, "xxxxxxxx", "xx", null, 8, true, false),
    makeSeg(40, 60, "01001000", "48", "72"),
    makeSeg(60, 100, "00000101", "05", "5"),
  ];
  return {
    path: "top.data_bus",
    scope: "top",
    name: "data_bus",
    width: 8,
    signed: false,
    in_cone: false,
    value_at_c1: "8'h48",
    hex_at_c1: "48",
    bin_at_c1: "01001000",
    dec_at_c1: "72",
    signed_dec_at_c1: "72",
    has_x_at_c1: false,
    has_z_at_c1: false,
    transitions: 4,
    segments,
  };
}

function makeSampleClkRow(): SignalTraceRow {
  const segments: WaveSegment[] = [
    makeSeg(0, 5, "0", "0", "0", 1),
    makeSeg(5, 10, "1", "1", "1", 1),
    makeSeg(10, 15, "0", "0", "0", 1),
    makeSeg(15, 20, "1", "1", "1", 1),
    makeSeg(20, 25, "0", "0", "0", 1),
  ];
  return {
    path: "top.clk",
    scope: "top",
    name: "clk",
    width: 1,
    signed: false,
    in_cone: false,
    value_at_c1: "1'b1",
    hex_at_c1: "1",
    bin_at_c1: "1",
    dec_at_c1: "1",
    signed_dec_at_c1: "1",
    has_x_at_c1: false,
    has_z_at_c1: false,
    transitions: 4,
    segments,
  };
}

function resetStudioState() {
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
    theme: "apple-calendar-light",
    showWelcome: false,
    paletteOpen: false,
    shortcutsOpen: false,
    diffModalOpen: false,
    whatIfOpen: false,
    whatIfInitialTab: "whatif",
    whatIfTargetSignal: null,
    whatIfLoading: false,
    whatIfResult: null,
    traceGroups: [],
    traceSignalConfigs: {},
    expandedBuses: [],
    waveMarkers: [],
    snapToEdge: true,
    zoomHistory: [],
    zoomHistoryIndex: -1,
    coverageReport: null,
    powerReport: null,
    assertionsReport: null,
    diagnosticsReport: null,
    activeForces: [],
    breakpoints: [],
    simBusy: false,
    aiLoading: false,
    copilotMessages: [],
    statusMessage: null,
    errorMessage: null,
    activeDockPanel: null,
  });
}

describe("Track 4 — SV Timescale Quantization, Markers, Search & Analog Helpers", () => {
  it("snapToTimescale strictly quantizes to exact integer multiples of precisionStep (zero fractional floats)", () => {
    expect(snapToTimescale(16.37, 1, 0, 100)).toBe(16);
    expect(snapToTimescale(16.72, 1, 0, 100)).toBe(17);
    expect(snapToTimescale(16.37, 5, 0, 100)).toBe(15);
    expect(snapToTimescale(17.6, 5, 0, 100)).toBe(20);
    expect(snapToTimescale(-12.4, 5, 0, 100)).toBe(0);
    expect(snapToTimescale(145.9, 10, 0, 100)).toBe(100);
    expect(Number.isInteger(snapToTimescale(33.333333, 1, 0, 140))).toBe(true);
    expect(snapToTimescale(23.4, 10, 10, 90) % 10).toBe(0);
  });

  it("formats SV timescale units, delta time, frequency, and nice tick steps", () => {
    const nsTs = resolveTimescale({
      timeunit_exp: -9,
      timeprecision_exp: -9,
      time_precision_step: 1,
      time_unit_label: "ns",
      timescale_str: "1ns / 1ns",
    });
    expect(formatTimeWithUnit(25, nsTs)).toBe("25ns");
    const df = formatDeltaAndFreq(10, nsTs);
    expect(df.deltaText).toBe("10ns");
    expect(df.freqText).toBe("100.00 MHz");

    const psTs = resolveTimescale({
      timeunit_exp: -9,
      timeprecision_exp: -12,
      time_precision_step: 1,
      time_unit_label: "ps",
      timescale_str: "1ns / 1ps",
    });
    expect(formatTimeWithUnit(500, psTs)).toBe("500ps");
    expect(formatDeltaAndFreq(500, psTs).freqText).toBe("2.00 GHz");

    // 10x / 100x scaled precisions (`10ps` exp=-11, `100ns` exp=-7): label & frequency must agree!
    const ts10ps = resolveTimescale({
      timeunit_exp: -9,
      timeprecision_exp: -11,
      time_precision_step: 1,
      time_unit_label: "ps",
      timescale_str: "1ns / 10ps",
    });
    expect(formatTimeWithUnit(5, ts10ps)).toBe("50ps");
    const df10ps = formatDeltaAndFreq(5, ts10ps);
    expect(df10ps.deltaText).toBe("50ps");
    expect(df10ps.freqText).toBe("20.00 GHz");

    const ts100ns = resolveTimescale({
      timeunit_exp: -6,
      timeprecision_exp: -7,
      time_precision_step: 1,
      time_unit_label: "ns",
      timescale_str: "1us / 100ns",
    });
    expect(formatTimeWithUnit(5, ts100ns)).toBe("500ns");
    const df100ns = formatDeltaAndFreq(5, ts100ns);
    expect(df100ns.deltaText).toBe("500ns");
    expect(df100ns.freqText).toBe("2.00 MHz");

    const tickTs = resolveTimescale({
      timeunit_exp: 1,
      timeprecision_exp: 1,
      time_precision_step: 5,
      time_unit_label: "ticks",
      timescale_str: "1 tick",
    });
    expect(formatTimeWithUnit(15, tickTs)).toBe("15t");
    expect(formatDeltaAndFreq(15, tickTs).freqText).toBeNull();
    expect(niceTimescaleTickStep(100, 600, 5) % 5).toBe(0);
  });

  it("findMagneticEdgeTime magnetically snaps within 8px of hovered row transition edges", () => {
    const bus = makeSampleBusRow();
    // Canvas 500px wide covering [0, 100] => 5px per time unit. Edge at t=25 is at x=125px.
    const nearEdge = findMagneticEdgeTime(128, bus, 0, 100, 500, 1, 0, 100, 8);
    expect(nearEdge.snappedToEdge).toBe(true);
    expect(nearEdge.time).toBe(25);

    // x=160px corresponds to t=32 (distance from t=25 is 35px, from t=40 is 40px -> no edge snap)
    const awayFromEdge = findMagneticEdgeTime(160, bus, 0, 100, 500, 1, 0, 100, 8);
    expect(awayFromEdge.snappedToEdge).toBe(false);
    expect(awayFromEdge.time).toBe(32);
  });

  it("supports named marker CRUD and precision-quantized normalization", () => {
    const r1 = createMarker([], 35.4, 1, 0, 140, "X-Fault", "rose");
    expect(r1.marker.time).toBe(35);
    expect(r1.marker.label).toBe("X-Fault");
    expect(r1.markers).toHaveLength(1);

    const r2 = createMarker(r1.markers, 12.2, 1, 0, 140);
    expect(r2.markers[0].time).toBe(12); // sorted chronologically
    expect(r2.markers[1].time).toBe(35);

    const renamed = renameMarker(r2.markers, r2.marker.id, "Reset Release");
    expect(renamed[0].label).toBe("Reset Release");

    const deleted = deleteMarker(renamed, r1.marker.id);
    expect(deleted).toHaveLength(1);
    expect(deleted[0].label).toBe("Reset Release");

    const normalized = normalizeMarkers(
      [{ id: "m1", label: "Loaded", time: 44.8, color: "emerald" }],
      5,
      100,
    );
    expect(normalized[0].time).toBe(45);
    expect(normalized[0].color).toBe("emerald");
  });

  it("searches values (==, !=), edges (rising, falling, any_edge), X/Z, and Tab transitions", () => {
    const bus = makeSampleBusRow();
    const clk = makeSampleClkRow();

    expect(findNextWaveMatch(bus, 0, "next", "eq", "8'h48")?.time).toBe(40);
    expect(findNextWaveMatch(bus, 0, "next", "eq", "72")?.time).toBe(40);
    expect(findNextWaveMatch(bus, 100, "prev", "eq", "12")?.time).toBe(10);
    expect(findNextWaveMatch(bus, 0, "next", "neq", "0")?.time).toBe(10);
    expect(findNextWaveMatch(bus, 0, "next", "xz", "")?.time).toBe(25);
    expect(findNextWaveMatch(bus, 50, "prev", "xz", "")?.time).toBe(25);

    expect(findNextWaveMatch(clk, 0, "next", "rising", "")?.time).toBe(5);
    expect(findNextWaveMatch(clk, 5, "next", "rising", "")?.time).toBe(15);
    expect(findNextWaveMatch(clk, 0, "next", "falling", "")?.time).toBe(10);
    expect(findNextWaveMatch(clk, 18, "prev", "falling", "")?.time).toBe(10);
    expect(findNextWaveMatch(bus, 10, "next", "any_edge", "")?.time).toBe(25);

    expect(findAdjacentTransition(bus, 10, "next")).toBe(25);
    expect(findAdjacentTransition(bus, 40, "prev")).toBe(25);
  });

  it("formats Octal radix and computes auto-scaled analog bounds cleanly", () => {
    const bus = makeSampleBusRow();
    expect(formatC1Value(bus, "oct")).toBe("8'o110");
    expect(formatSegValue(bus.segments[3], 8, "oct")).toBe("0o110");

    expect(parseAnalogNumber(bus.segments[2])).toBeNull(); // X segment
    expect(parseAnalogNumber(bus.segments[3])).toBe(72);

    const scale = computeAnalogScale(bus.segments);
    expect(scale.minVal).toBe(0);
    expect(scale.maxVal).toBe(72);
    expect(scale.span).toBe(72);
  });

  it("formats and auto-scales native IEEE-754 real analog traces", () => {
    const realRow: SignalTraceRow = {
      path: "top.vout",
      scope: "top",
      name: "vout",
      width: 64,
      signed: false,
      is_real: true,
      in_cone: false,
      value_at_c1: "1.8",
      hex_at_c1: "1.8",
      bin_at_c1: "0",
      dec_at_c1: "1.8",
      signed_dec_at_c1: "1.8",
      has_x_at_c1: false,
      has_z_at_c1: false,
      transitions: 3,
      segments: [
        {
          t_start: 0,
          t_end: 10,
          value: "-1.25",
          hex: "-1.25",
          bin: "0",
          dec: "-1.25",
          signed_dec: "-1.25",
          bit4: null,
          has_x: false,
          has_z: false,
          forced: false,
        },
        {
          t_start: 10,
          t_end: 20,
          value: "1.8",
          hex: "1.8",
          bin: "0",
          dec: "1.8",
          signed_dec: "1.8",
          bit4: null,
          has_x: false,
          has_z: false,
          forced: false,
        },
        {
          t_start: 20,
          t_end: 30,
          value: "3.3",
          hex: "3.3",
          bin: "0",
          dec: "3.3",
          signed_dec: "3.3",
          bit4: null,
          has_x: false,
          has_z: false,
          forced: false,
        },
      ],
    };
    expect(formatC1Value(realRow, "hex")).toBe("1.8");
    expect(formatSegValue(realRow.segments[2], 64, "hex", true)).toBe("3.3");
    expect(parseAnalogNumber(realRow.segments[0])).toBeCloseTo(-1.25, 6);
    const rScale = computeAnalogScale(realRow.segments);
    expect(rScale.minVal).toBeCloseTo(-1.25, 6);
    expect(rScale.maxVal).toBeCloseTo(3.3, 6);
  });

  it("enforces strict DnD MIME hygiene (never hijacks Dockview pane drags)", () => {
    const dockviewDt = {
      types: ["dockview/panel", "text/plain"],
      getData: () => "",
    } as unknown as DataTransfer;
    expect(hasAllowedWaveDndMime(dockviewDt)).toBe(false);

    const signalDt = {
      types: [DND_SIGNAL_MIME],
      getData: () => "",
    } as unknown as DataTransfer;
    expect(hasAllowedWaveDndMime(signalDt)).toBe(true);

    const traceDt = {
      types: [DND_WAVE_TRACE_MIME],
      getData: () => "",
    } as unknown as DataTransfer;
    expect(hasAllowedWaveDndMime(traceDt)).toBe(true);
  });
});

describe("Track 4 — VCS / Verdi Interactive Waveform UI & Gestures", () => {
  beforeEach(() => {
    resetStudioState();
  });

  it("renders clean signal rows with ZERO legacy C/X/↑/↓/× inline buttons and strict Dockview DnD isolation", async () => {
    render(<App />);
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toBeInTheDocument(),
    );

    const rows = document.querySelectorAll('[data-testid^="trace-row-"]');
    expect(rows.length).toBeGreaterThanOrEqual(4);
    for (const row of rows) {
      const buttons = Array.from(row.querySelectorAll("button"));
      for (const btn of buttons) {
        const txt = (btn.textContent ?? "").trim();
        expect(["C", "X", "↑", "↓", "×"]).not.toContain(txt);
        expect(btn.getAttribute("data-testid") ?? "").toMatch(/^expand-bus-/);
      }
    }

    // Dockview dragover inside App must NOT activate waveform drop target
    const traceView = screen.getByTestId("trace-view");
    const dockEvent = new Event("dragover", { bubbles: true, cancelable: true });
    Object.defineProperty(dockEvent, "dataTransfer", {
      value: { types: ["dockview/panel"], getData: () => "" },
    });
    traceView.dispatchEvent(dockEvent);
    expect(traceView).toHaveAttribute("data-drop-active", "false");
  });

  it("never calls preventDefault() on Dockview dragover/drop events in standalone TraceView", () => {
    const standalone = render(
      <TraceView
        waveform={{
          t_start: 0,
          t_end: 100,
          end_time: 100,
          cursor_primary: 20,
          cursor_secondary: null,
          rows: [makeSampleBusRow()],
        }}
        annotations={[]}
        radix="hex"
        theme="apple-calendar-light"
        selectedSignal={null}
        onSelectSignal={vi.fn()}
        onFocusTime={vi.fn()}
        onZoomBy={vi.fn()}
        onRemoveSignal={vi.fn()}
        onRunCone={vi.fn()}
        onRunXOrigin={vi.fn()}
      />,
    );
    const soloWave = standalone.getByTestId("trace-view");
    const soloDragOver = new Event("dragover", { bubbles: true, cancelable: true });
    Object.defineProperty(soloDragOver, "dataTransfer", {
      value: { types: ["dockview/panel"], getData: () => "" },
    });
    soloWave.dispatchEvent(soloDragOver);
    expect(soloDragOver.defaultPrevented).toBe(false);
    expect(soloWave).toHaveAttribute("data-drop-active", "false");

    const soloDrop = new Event("drop", { bubbles: true, cancelable: true });
    Object.defineProperty(soloDrop, "dataTransfer", {
      value: { types: ["dockview/panel"], getData: () => "" },
    });
    soloWave.dispatchEvent(soloDrop);
    expect(soloDrop.defaultPrevented).toBe(false);
  });

  it("supports left-drag rubber-band zoom, zoom history [ / ], right-to-left zoom full, and quantized C1/C2 clicks", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("wave-canvas")).toBeInTheDocument());

    const canvas = screen.getByTestId("wave-canvas");
    vi.spyOn(canvas, "getBoundingClientRect").mockReturnValue({
      x: 0,
      y: 0,
      left: 0,
      top: 0,
      right: 640,
      bottom: 300,
      width: 640,
      height: 300,
      toJSON: () => ({}),
    });

    const initialEnd = Number(canvas.getAttribute("data-t-end"));
    expect(initialEnd).toBeGreaterThan(20);

    // 1. Left-to-right drag -> rubber-band box appears, release zooms into narrower window
    fireEvent.mouseDown(canvas, { button: 0, clientX: 160, clientY: 60 });
    fireEvent.mouseMove(canvas, { button: 0, clientX: 320, clientY: 60 });
    const zoomBox = screen.getByTestId("wave-zoom-box");
    expect(zoomBox).toHaveAttribute("data-direction", "ltr");
    fireEvent.mouseUp(canvas, { button: 0, clientX: 320, clientY: 60 });

    await waitFor(() => {
      const tStart = Number(canvas.getAttribute("data-t-start"));
      const tEnd = Number(canvas.getAttribute("data-t-end"));
      expect(tEnd - tStart).toBeLessThan(initialEnd);
      expect(Number.isInteger(tStart)).toBe(true);
      expect(Number.isInteger(tEnd)).toBe(true);
    });

    const zoomedStart = Number(canvas.getAttribute("data-t-start"));
    const zoomedEnd = Number(canvas.getAttribute("data-t-end"));

    // 2. Zoom Back `[` restores full window; Zoom Forward `]` re-applies zoomed window
    fireEvent.keyDown(window, { key: "[" });
    await waitFor(() => {
      expect(Number(canvas.getAttribute("data-t-start"))).toBe(0);
      expect(Number(canvas.getAttribute("data-t-end"))).toBe(initialEnd);
    });

    fireEvent.keyDown(window, { key: "]" });
    await waitFor(() => {
      expect(Number(canvas.getAttribute("data-t-start"))).toBe(zoomedStart);
      expect(Number(canvas.getAttribute("data-t-end"))).toBe(zoomedEnd);
    });

    // 3. Right-to-left drag -> VCS/Verdi Zoom Full [0, endMax]
    fireEvent.mouseDown(canvas, { button: 0, clientX: 400, clientY: 60 });
    fireEvent.mouseMove(canvas, { button: 0, clientX: 180, clientY: 60 });
    expect(screen.getByTestId("wave-zoom-box")).toHaveAttribute("data-direction", "rtl");
    fireEvent.mouseUp(canvas, { button: 0, clientX: 180, clientY: 60 });

    await waitFor(() => {
      expect(Number(canvas.getAttribute("data-t-start"))).toBe(0);
      expect(Number(canvas.getAttribute("data-t-end"))).toBe(initialEnd);
    });

    // 4. Single click places quantized C1; Shift+Click places quantized C2 with Δt & frequency readout
    // Disable magnetic snap first to verify strict timescale quantization at an arbitrary pixel
    fireEvent.click(screen.getByTestId("wave-snap-edge-toggle"));
    expect(screen.getByTestId("wave-snap-edge-toggle")).toHaveAttribute("aria-pressed", "false");

    fireEvent.mouseDown(canvas, { button: 0, clientX: 100, clientY: 12 });
    fireEvent.mouseUp(canvas, { button: 0, clientX: 100, clientY: 12 });
    await waitFor(() => {
      const c1 = Number(canvas.getAttribute("data-c1"));
      expect(Number.isInteger(c1)).toBe(true);
      expect(c1).toBeGreaterThan(0);
    });

    fireEvent.mouseDown(canvas, { button: 0, clientX: 250, clientY: 12, shiftKey: true });
    fireEvent.mouseUp(canvas, { button: 0, clientX: 250, clientY: 12, shiftKey: true });
    await waitFor(() => {
      const c2 = Number(canvas.getAttribute("data-c2"));
      expect(Number.isInteger(c2)).toBe(true);
      expect(screen.getByTestId("wave-cursor-readout").textContent).toMatch(/Δt=.*MHz|GHz/);
    });
  });

  it("manages named markers (M key, +Marker button, ruler double-click, panel CRUD) and persists them in .svppw", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("wave-canvas")).toBeInTheDocument());

    const canvas = screen.getByTestId("wave-canvas");
    vi.spyOn(canvas, "getBoundingClientRect").mockReturnValue({
      x: 0,
      y: 0,
      left: 0,
      top: 0,
      right: 640,
      bottom: 300,
      width: 640,
      height: 300,
      toJSON: () => ({}),
    });

    // Drop marker via toolbar button
    await user.click(screen.getByTestId("wave-add-marker"));
    expect(screen.getAllByTestId("wave-marker-flag")).toHaveLength(1);

    // Drop marker via double-click on ruler (y=12 <= RULER_H=26)
    fireEvent.doubleClick(canvas, { clientX: 320, clientY: 12 });
    expect(screen.getAllByTestId("wave-marker-flag")).toHaveLength(2);

    // Open markers panel and verify list, click-to-jump, rename, and .svppw round-trip
    await user.click(screen.getByTestId("wave-markers-toggle"));
    const panel = screen.getByTestId("wave-markers-panel");
    expect(panel).toBeInTheDocument();

    const firstFlag = screen.getAllByTestId("wave-marker-flag")[0];
    const flagTime = Number(firstFlag.getAttribute("data-marker-time"));
    await user.click(firstFlag);
    await waitFor(() => expect(Number(canvas.getAttribute("data-c1"))).toBe(flagTime));

    // Rename & persist via .svppw
    const firstId = useStudioStore.getState().waveMarkers[0].id;
    useStudioStore.getState().renameWaveMarker(firstId, "Fault Edge");
    useStudioStore.getState().setSignalConfig("x_origin_pipe.stage1_q", {
      radix: "oct",
      displayMode: "analog_linear",
      rowHeight: "tall",
      color: "cyan",
    });

    const savedJson = useStudioStore.getState().saveSvppwLayout();
    const parsed = JSON.parse(savedJson);
    expect(parsed.markers).toHaveLength(2);
    expect(parsed.markers.some((m: { label: string }) => m.label === "Fault Edge")).toBe(true);
    expect(parsed.signalConfigs["x_origin_pipe.stage1_q"].rowHeight).toBe("tall");
    expect(parsed.signalConfigs["x_origin_pipe.stage1_q"].displayMode).toBe("analog_linear");

    useStudioStore.setState({ waveMarkers: [], traceSignalConfigs: {} });
    await useStudioStore.getState().loadSvppwLayout(savedJson);

    const restored = useStudioStore.getState();
    expect(restored.waveMarkers).toHaveLength(2);
    expect(restored.waveMarkers.some((m) => m.label === "Fault Edge")).toBe(true);
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].radix).toBe("oct");
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].rowHeight).toBe("tall");
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].displayMode).toBe("analog_linear");
  });

  it("opens Portal Context Menu at z-index 10000 with Octal, Analog Linear, Row Height, and exercises Search + Delta Popover", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.stage1_q")).toBeInTheDocument(),
    );

    const rowEl = screen.getByTestId("trace-row-x_origin_pipe.stage1_q");
    fireEvent.contextMenu(rowEl, { clientX: 140, clientY: 180 });

    const portalRoot = screen.getByTestId("wave-trace-context-menu");
    expect(portalRoot.parentElement).toBe(document.body);
    expect(portalRoot.style.zIndex).toBe("10000");

    // Select Row Height = Tall (44px)
    await user.click(within(portalRoot).getByTestId("ctx-height-tall"));
    expect(rowEl).toHaveAttribute("data-row-height", "tall");

    // Reopen and select Octal radix
    fireEvent.contextMenu(rowEl, { clientX: 140, clientY: 180 });
    await user.click(screen.getByTestId("ctx-radix-oct"));
    expect(rowEl).toHaveAttribute("data-radix", "oct");

    // Reopen and select Analog (Linear)
    fireEvent.contextMenu(rowEl, { clientX: 140, clientY: 180 });
    await user.click(screen.getByTestId("ctx-mode-analog-linear"));
    expect(rowEl).toHaveAttribute("data-display-mode", "analog_linear");

    // Search bar: search `stage1_q` for `== 48` forward from t=0
    await useStudioStore.getState().focusTime(0, 140, 0, null);
    await user.selectOptions(screen.getByTestId("wave-search-mode"), "eq");
    await user.clear(screen.getByTestId("wave-search-input"));
    await user.type(screen.getByTestId("wave-search-input"), "48");
    await user.click(screen.getByTestId("wave-search-next"));

    await waitFor(() => {
      expect(useStudioStore.getState().workspace?.ui_state.viewport.cursor_primary).toBe(35);
    });

    // Delta-cycle popover at C1=35 (where stage1_q transitions to 8'h48)
    await user.click(screen.getByTestId("wave-delta-btn"));
    const deltaPop = await screen.findByTestId("wave-delta-popover");
    expect(deltaPop.parentElement).toBe(document.body);
    expect(deltaPop.style.zIndex).toBe("10000");
    expect(within(deltaPop).getAllByTestId("wave-delta-entry").length).toBeGreaterThanOrEqual(1);
    expect(DEFAULT_TIMESCALE.time_unit_label).toBe("ns");
  });
});
