// =============================================================================
// apps/svpp-studio/src/__tests__/phase3_features.test.tsx
// Tier 1 Vitest Suite for Phase 3A & 3B:
//   - Bidirectional GTKWave `.gtkw` parser & serializer roundtrip
//   - Canonical sorted-key `.svpp-session` serialization & restore
//   - WCP SSE signal color handling, workspace hot-reload & active loads tracing
//   - Verdi cross-probing (`N`/`Shift+N`, canvas double-click driver jump, `Ctrl+W`)
//   - Native Canvas2D SVA assertion glyphs & UPF 3.1 power-domain track shading
// =============================================================================

import { fireEvent, render, screen } from "@testing-library/react";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { SourceView } from "../components/SourceView";
import { TraceView } from "../components/TraceView";
import { useStudioStore } from "../store/studioStore";
import type {
  AssertionSummary,
  PowerReportPayload,
  SignalTraceRow,
  WaveformWindowPayload,
} from "../types";
import { renderWaveformCanvas, RULER_H, type DisplayRow } from "../waveform/canvasRenderer";
import {
  normalizeWcpColor,
  parseGtkw,
  parseSvppSession,
  serializeGtkw,
  serializeSvppSession,
} from "../waveform/gtkw";
import { getGlobalCanvasAudit, resetGlobalCanvasAudit } from "../waveform/validatingCanvasProxy";

function makeMock2dContext(): {
  ctx: CanvasRenderingContext2D;
  calls: { fn: string; args: unknown[] }[];
} {
  const calls: { fn: string; args: unknown[] }[] = [];
  const base: Record<string, unknown> = {
    fillStyle: "#000",
    strokeStyle: "#000",
    lineWidth: 1,
    font: "10px monospace",
    textBaseline: "middle",
    textAlign: "left",
    globalAlpha: 1,
  };
  for (const name of [
    "setTransform",
    "fillRect",
    "strokeRect",
    "beginPath",
    "moveTo",
    "lineTo",
    "closePath",
    "stroke",
    "fill",
    "fillText",
    "save",
    "restore",
    "clip",
    "rect",
    "setLineDash",
  ]) {
    base[name] = (...args: unknown[]) => {
      calls.push({ fn: name, args });
    };
  }
  return { ctx: base as unknown as CanvasRenderingContext2D, calls };
}

function makeSampleWaveform(): WaveformWindowPayload {
  const rowA: SignalTraceRow = {
    path: "top.pd_core.stage1_q",
    name: "stage1_q",
    scope: "top.pd_core",
    width: 8,
    signed: false,
    in_cone: false,
    transitions: 3,
    value_at_c1: "8'h0a",
    hex_at_c1: "0a",
    bin_at_c1: "00001010",
    dec_at_c1: "10",
    signed_dec_at_c1: "10",
    has_x_at_c1: false,
    has_z_at_c1: false,
    segments: [
      { t_start: 0, t_end: 20, value: "8'h00", hex: "00", bin: "00000000", dec: "0", signed_dec: "0", bit4: null, has_x: false, has_z: false, forced: false },
      { t_start: 20, t_end: 45, value: "8'h0a", hex: "0a", bin: "00001010", dec: "10", signed_dec: "10", bit4: null, has_x: false, has_z: false, forced: false },
      { t_start: 45, t_end: 80, value: "8'hxx", hex: "xx", bin: "xxxxxxxx", dec: null, signed_dec: null, bit4: null, has_x: true, has_z: false, forced: false },
    ],
  };
  const rowB: SignalTraceRow = {
    path: "top.pd_core.data_out",
    name: "data_out",
    scope: "top.pd_core",
    width: 1,
    signed: false,
    in_cone: true,
    transitions: 2,
    value_at_c1: "1'b1",
    hex_at_c1: "1",
    bin_at_c1: "1",
    dec_at_c1: "1",
    signed_dec_at_c1: "1",
    has_x_at_c1: false,
    has_z_at_c1: false,
    segments: [
      { t_start: 0, t_end: 30, value: "1'b0", hex: "0", bin: "0", dec: "0", signed_dec: "0", bit4: "0", has_x: false, has_z: false, forced: false },
      { t_start: 30, t_end: 80, value: "1'b1", hex: "1", bin: "1", dec: "1", signed_dec: "1", bit4: "1", has_x: false, has_z: false, forced: false },
    ],
  };
  return {
    t_start: 0,
    t_end: 80,
    end_time: 80,
    cursor_primary: 20,
    cursor_secondary: null,
    rows: [rowA, rowB],
    timeunit_exp: -9,
    timeprecision_exp: -9,
    time_precision_step: 1,
    time_unit_label: "ns",
    timescale_str: "1ns/1ns",
  };
}

describe("Phase 3A: Bidirectional .gtkw & Canonical .svpp-session Interchange", () => {
  it("roundtrips GTKWave .gtkw files (radices, analog, colors, groups, cursors, markers, bus ranges)", () => {
    const rawGtkw = [
      "[*] GTKWave Analyzer v3.3",
      "[timestart] 10",
      "*0.0 35 15 55 -1 -1",
      "[markername] A ResetDone",
      "[markername] B FirstX",
      "@800200",
      "-Pipeline",
      "@22",
      "[color] 3",
      "top.stage1_q[7:0]",
      "@8024",
      "[color] 4",
      "top.count[3:0]",
      "@1000200",
      "-grp_end",
      "@40",
      "top.clk",
    ].join("\n");

    const parsed = parseGtkw(rawGtkw);
    expect(parsed.signals).toEqual(["top.stage1_q", "top.count", "top.clk"]);
    expect(parsed.groups).toHaveLength(1);
    expect(parsed.groups[0].name).toBe("Pipeline");
    expect(parsed.groups[0].collapsed).toBe(false);
    expect(parsed.signalConfigs["top.stage1_q"]).toMatchObject({
      radix: "hex",
      color: "emerald",
      groupId: parsed.groups[0].id,
    });
    expect(parsed.signalConfigs["top.count"]).toMatchObject({
      radix: "dec",
      displayMode: "analog",
      color: "cyan",
      groupId: parsed.groups[0].id,
    });
    expect(parsed.signalConfigs["top.clk"]).toMatchObject({ radix: "bin" });
    expect(parsed.viewport?.t_start).toBe(10);
    expect(parsed.viewport?.cursor_primary).toBe(35);
    expect(parsed.markers.map((m) => [m.label, m.time])).toEqual([
      ["ResetDone", 15],
      ["FirstX", 55],
    ]);

    const serialized = serializeGtkw({
      signals: parsed.signals,
      groups: parsed.groups,
      signalConfigs: parsed.signalConfigs,
      markers: parsed.markers,
      viewport: parsed.viewport,
      radix: "hex",
      dumpfile: "sim.fst",
    });
    const reparsed = parseGtkw(serialized);
    expect(reparsed.signals).toEqual(parsed.signals);
    expect(reparsed.groups.map((g) => g.name)).toEqual(["Pipeline"]);
    expect(reparsed.signalConfigs["top.stage1_q"]?.color).toBe("emerald");
    expect(reparsed.signalConfigs["top.count"]?.displayMode).toBe("analog");
    expect(reparsed.markers.map((m) => [m.label, m.time])).toEqual([
      ["ResetDone", 15],
      ["FirstX", 55],
    ]);
  });

  it("produces deterministic recursively sorted-key .svpp-session JSON", () => {
    const a = serializeSvppSession({
      schema: "svpp.session/1",
      version: 1,
      source_path: "demo/x_origin_pipe.sv",
      demo_key: "x-origin",
      signals: ["top.b", "top.a"],
      groups: [],
      signalConfigs: {
        "top.b": { color: "rose", radix: "bin" },
        "top.a": { radix: "hex", color: "emerald" },
      },
      expandedBuses: [],
      markers: [{ id: "m1", time: 25, label: "Fail", color: "rose" }],
      radix: "hex",
      theme: "graphite-mono-dark",
      layoutPreset: "debug",
      showSvaOverlay: true,
      showUpfOverlay: false,
    });
    const b = serializeSvppSession({
      version: 1,
      schema: "svpp.session/1",
      demo_key: "x-origin",
      source_path: "demo/x_origin_pipe.sv",
      radix: "hex",
      signals: ["top.b", "top.a"],
      expandedBuses: [],
      groups: [],
      markers: [{ color: "rose", label: "Fail", time: 25, id: "m1" }],
      signalConfigs: {
        "top.a": { color: "emerald", radix: "hex" },
        "top.b": { radix: "bin", color: "rose" },
      },
      layoutPreset: "debug",
      theme: "graphite-mono-dark",
      showUpfOverlay: false,
      showSvaOverlay: true,
    });
    expect(a).toBe(b);
    const parsed = parseSvppSession(a);
    expect(parsed.schema).toBe("svpp.session/1");
    expect(parsed.showUpfOverlay).toBe(false);
    expect(parsed.theme).toBe("graphite-mono-dark");
  });

  it("normalizes WCP color names and runs store reload / active loads / session actions", async () => {
    expect(normalizeWcpColor("green")).toBe("emerald");
    expect(normalizeWcpColor("BLUE")).toBe("cyan");
    expect(normalizeWcpColor("red")).toBe("rose");
    expect(normalizeWcpColor("unknown")).toBe("default");

    await useStudioStore.getState().init();
    useStudioStore.getState().handleWcpSignalColor({ signal: "x_origin_pipe.data_out", color: "green" });
    expect(useStudioStore.getState().traceSignalConfigs["x_origin_pipe.data_out"]?.color).toBe("emerald");

    await useStudioStore.getState().reloadWorkspace();
    expect(useStudioStore.getState().statusMessage).toContain("Hot-reloaded");

    const loads = await useStudioStore.getState().runTraceLoads("x_origin_pipe.stage1_q", 50);
    expect(loads?.schema).toBe("svpp.loads/1");
    expect(useStudioStore.getState().lastActiveLoads?.signal).toBe("x_origin_pipe.stage1_q");

    const exportedGtkw = useStudioStore.getState().exportGtkw(false);
    expect(exportedGtkw).toContain("x_origin_pipe");
    const exportedSession = useStudioStore.getState().exportSession(false);
    expect(exportedSession).toContain('"schema": "svpp.session/1"');
  });
});

describe("Phase 3B: Verdi Cross-Probing & SVA/UPF Canvas2D Track Overlays", () => {
  beforeEach(() => {
    resetGlobalCanvasAudit();
  });

  it("steps next/prev signal edge with N / Shift+N and double-clicks canvas for active driver", () => {
    const wave = makeSampleWaveform();
    const onFocusTime = vi.fn();
    const onSelectSignal = vi.fn();
    const runConeSpy = vi.fn().mockResolvedValue(undefined);
    useStudioStore.setState({ runCone: runConeSpy });

    render(
      <TraceView
        waveform={wave}
        annotations={[]}
        radix="hex"
        theme="graphite-mono-light"
        selectedSignal="top.pd_core.stage1_q"
        onSelectSignal={onSelectSignal}
        onFocusTime={onFocusTime}
        onZoomBy={vi.fn()}
        onRemoveSignal={vi.fn()}
        onRunCone={vi.fn()}
        onRunXOrigin={vi.fn()}
      />,
    );

    // N steps from C1=20 -> next edge at 45
    fireEvent.keyDown(window, { key: "n" });
    expect(onFocusTime).toHaveBeenLastCalledWith(0, 80, 45, null);

    // Shift+N steps backward from C1=20 -> previous edge at 0
    fireEvent.keyDown(window, { key: "N", shiftKey: true });
    expect(onFocusTime).toHaveBeenLastCalledWith(0, 80, 0, null);

    // Double-click canvas below ruler -> triggers active driver cone jump at clicked signal & time
    const canvas = screen.getByTestId("wave-canvas");
    vi.spyOn(canvas, "getBoundingClientRect").mockReturnValue({
      left: 0,
      top: 0,
      right: 400,
      bottom: 200,
      width: 400,
      height: 200,
      x: 0,
      y: 0,
      toJSON: () => ({}),
    });
    fireEvent.doubleClick(canvas, { clientX: 200, clientY: RULER_H + 14 });
    expect(onSelectSignal).toHaveBeenCalledWith("top.pd_core.stage1_q");
    expect(runConeSpy).toHaveBeenCalled();
  });

  it("supports Ctrl+W and +Wave pill in SourceView to add focused signal to waveform", () => {
    const onAdd = vi.fn();
    render(
      <SourceView
        file="demo/x_origin_pipe.sv"
        text={"module top;\n  logic [7:0] stage1_q;\n  assign stage1_q = 8'h0;\nendmodule\n"}
        focusLine={2}
        sourceFiles={["demo/x_origin_pipe.sv"]}
        causalSignals={[]}
        liveSignals={[
          {
            name: "stage1_q",
            path: "top.stage1_q",
            scope: "top",
            width: 8,
            signed: false,
            value_at_c1: "8'h00",
            has_x: false,
            has_z: false,
            watched: false,
            in_cone: false,
          },
        ]}
        c1={10}
        onSelectFile={vi.fn()}
        onAddSignalToWave={onAdd}
      />,
    );

    const addBtn = screen.getByTestId("source-add-wave-btn");
    fireEvent.click(addBtn);
    expect(onAdd).toHaveBeenCalledWith("top.stage1_q");

    const wrap = screen.getByTestId("source-view");
    fireEvent.keyDown(wrap, { key: "w", ctrlKey: true });
    expect(onAdd).toHaveBeenCalledTimes(2);
  });

  it("renders native SVA assertion glyphs and UPF 3.1 power-domain shading bands with 0 NaN violations", () => {
    const wave = makeSampleWaveform();
    const displayRows: DisplayRow[] = wave.rows.map((row, idx) => ({
      kind: "signal",
      row,
      cfg: {},
      isExpanded: false,
      rawIndex: idx,
      height: 28,
      y: RULER_H + idx * 28,
    }));

    const assertions: AssertionSummary[] = [
      {
        id: "a1",
        label: "a_valid_ack",
        kind: "assert",
        status: "PASS",
        pass_count: 4,
        fail_count: 0,
        vacuous_count: 0,
        cover_count: 0,
        first_fail_time: null,
        first_hit_time: 25,
        loc: "top.sv:42",
        message: "ok",
      },
      {
        id: "a2",
        label: "a_no_x_out",
        kind: "assert",
        status: "FAIL",
        pass_count: 1,
        fail_count: 1,
        vacuous_count: 0,
        cover_count: 0,
        first_fail_time: 50,
        first_hit_time: 10,
        loc: "top.sv:55",
        message: "X detected",
      },
      {
        id: "a3",
        label: "a_idle_vac",
        kind: "assert",
        status: "VACUOUS",
        pass_count: 0,
        fail_count: 0,
        vacuous_count: 3,
        cover_count: 0,
        first_fail_time: null,
        first_hit_time: 65,
        loc: "top.sv:60",
        message: "vacuous",
      },
    ];

    const powerReport: PowerReportPayload = {
      upf_version: "3.1",
      active_pst_state: "SLEEP",
      domains: [
        {
          name: "PD_CORE",
          scope: "top.pd_core",
          state: "OFF",
          supply_net: "VDD_CORE",
          voltage: "0.0V",
          isolation_strategy: "ISO_CORE",
          retention_strategy: "RET_CORE",
          corrupted_signals: 2,
        },
      ],
      lint_findings: [],
      transitions: [
        { time: 15, from_state: "ON", to_state: "ISOLATED" },
        { time: 35, from_state: "ISOLATED", to_state: "RETENTION" },
        { time: 55, from_state: "RETENTION", to_state: "OFF" },
      ],
    };

    const canvasOff = document.createElement("canvas");
    const mockOff = makeMock2dContext();
    vi.spyOn(canvasOff, "getContext").mockReturnValue(mockOff.ctx);
    renderWaveformCanvas({
      canvas: canvasOff,
      canvasW: 600,
      totalH: RULER_H + 56,
      displayRows,
      annotations: [],
      markers: [],
      assertions,
      powerReport,
      showSvaOverlay: false,
      showUpfOverlay: false,
      tStart: 0,
      tEnd: 80,
      c1: 20,
      c2: null,
      radix: "hex",
      theme: "graphite-mono-light",
      timescale: {
        timeunit_exp: -9,
        timeprecision_exp: -9,
        time_precision_step: 1,
        time_unit_label: "ns",
        timescale_str: "1ns/1ns",
      },
      hover: null,
    });

    const canvasOn = document.createElement("canvas");
    const mockOn = makeMock2dContext();
    vi.spyOn(canvasOn, "getContext").mockReturnValue(mockOn.ctx);
    renderWaveformCanvas({
      canvas: canvasOn,
      canvasW: 600,
      totalH: RULER_H + 56,
      displayRows,
      annotations: [],
      markers: [],
      assertions,
      powerReport,
      showSvaOverlay: true,
      showUpfOverlay: true,
      tStart: 0,
      tEnd: 80,
      c1: 20,
      c2: null,
      radix: "hex",
      theme: "graphite-mono-dark",
      timescale: {
        timeunit_exp: -9,
        timeprecision_exp: -9,
        time_precision_step: 1,
        time_unit_label: "ns",
        timescale_str: "1ns/1ns",
      },
      hover: null,
    });

    expect(mockOn.calls.length).toBeGreaterThan(mockOff.calls.length + 15);
    const drawnTexts = mockOn.calls.filter((c) => c.fn === "fillText").map((c) => String(c.args[0]));
    expect(drawnTexts.some((t) => t.includes("PD_CORE:ISO"))).toBe(true);
    expect(drawnTexts.some((t) => t.includes("PD_CORE:RET"))).toBe(true);
    expect(drawnTexts.some((t) => t.includes("PD_CORE:OFF"))).toBe(true);
    expect(drawnTexts.some((t) => t.includes("✕ a_no_x_out"))).toBe(true);
    expect(drawnTexts.some((t) => t.includes("✓ a_valid_ack"))).toBe(true);
    expect(drawnTexts.some((t) => t.includes("◇ a_idle_vac"))).toBe(true);

    const audit = getGlobalCanvasAudit();
    expect(audit.nanViolations).toHaveLength(0);
  });
});
