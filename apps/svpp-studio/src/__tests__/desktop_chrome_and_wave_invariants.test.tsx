// =============================================================================
// desktop_chrome_and_wave_invariants.test.tsx
// Regression invariants for:
//  1. macOS titlebar SVG drag-shield (clicking <svg>/<path> inside +/-/Fit
//     buttons must NEVER call native `startDragging` and move the window).
//  2. svWave zoom region retention & anti-0ns-snap (zooming in/out preserves
//     the zoomed region even when C1 sits at 0ns or outside the window).
//  3. svWave horizontal timeline scrollbar & trackpad deltaX panning.
//  4. svSource breakpoint toggle & C1 move must NOT scroll the editor back up.
// =============================================================================

import { cleanup, fireEvent, render, screen } from "@testing-library/react";
import { EditorView } from "@codemirror/view";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { ContextBar } from "../components/ContextBar";
import { MenuBar } from "../components/MenuBar";
import { SourceView } from "../components/SourceView";
import { TraceView } from "../components/TraceView";
import { createMockWaveformWindow, createMockWorkspace } from "../mockData";
import { useStudioStore } from "../store/studioStore";
import type { SignalTraceRow } from "../types";
import { RULER_H, renderWaveformCanvas, type DisplayRow } from "../waveform/canvasRenderer";

beforeEach(() => {
  delete document.documentElement.dataset.platform;
  delete document.documentElement.dataset.fullscreen;
});

afterEach(() => {
  cleanup();
  vi.restoreAllMocks();
  delete document.documentElement.dataset.platform;
  delete document.documentElement.dataset.fullscreen;
  const w = window as unknown as { webkit?: unknown };
  delete w.webkit;
});

describe("macOS titlebar SVG drag-shield & fullscreen guard", () => {
  it("never triggers startDragging when clicking <svg> or <path> inside +/-/Fit toolbar buttons", () => {
    const postMessage = vi.fn();
    (window as unknown as { webkit: unknown }).webkit = {
      messageHandlers: { svppWindow: { postMessage } },
    };

    const ws = createMockWorkspace("x-origin");
    const onZoomIn = vi.fn();
    const onZoomOut = vi.fn();
    const onFitAll = vi.fn();

    const { container } = render(
      <MenuBar
        macOverlay={true}
        menus={[
          { label: "File", items: [{ label: "Open…", onClick: () => {} }] },
          { label: "View", items: [{ label: "Toggle Full Screen", onClick: () => {} }] },
        ]}
      >
        <ContextBar
          workspace={ws}
          radix="hex"
          simBusy={false}
          onLoadDemo={() => {}}
          onPickFile={() => {}}
          onSimControl={() => {}}
          onOpenWhatIf={() => {}}
          onZoomIn={onZoomIn}
          onZoomOut={onZoomOut}
          onFitAll={onFitAll}
          onRadixChange={() => {}}
          onOpenDiff={() => {}}
          onSaveLayout={() => {}}
          onLoadLayoutJson={() => {}}
          onOpenPanel={() => {}}
        />
      </MenuBar>,
    );

    // Click directly on <svg> AND innermost <path>/<line>/<rect> inside +/-/Fit and all icon buttons.
    const iconButtons = Array.from(container.querySelectorAll<HTMLButtonElement>(".ico-btn"));
    expect(iconButtons.length).toBeGreaterThanOrEqual(8);
    for (const btn of iconButtons) {
      const svg = btn.querySelector("svg");
      expect(svg).not.toBeNull();
      fireEvent.mouseDown(svg!, { button: 0, detail: 1 });
      const inner = svg!.querySelector("path, line, rect, circle, polyline, polygon");
      if (inner) {
        fireEvent.mouseDown(inner, { button: 0, detail: 1 });
      }
    }
    expect(postMessage).not.toHaveBeenCalled();

    // Clicking +, -, Fit triggers their zoom callbacks cleanly without moving the window.
    fireEvent.click(screen.getByTestId("tb-zoom-in"));
    fireEvent.click(screen.getByTestId("tb-zoom-out"));
    fireEvent.click(screen.getByTestId("tb-zoom-fit"));
    expect(onZoomIn).toHaveBeenCalledTimes(1);
    expect(onZoomOut).toHaveBeenCalledTimes(1);
    expect(onFitAll).toHaveBeenCalledTimes(1);
    expect(postMessage).not.toHaveBeenCalled();

    // Clicking empty titlebar chrome in windowed mode DOES trigger native drag.
    const header = screen.getByTestId("unified-top-toolbar");
    fireEvent.mouseDown(header, { button: 0, detail: 1 });
    expect(postMessage).toHaveBeenCalledWith({ action: "startDragging" });

    // In fullscreen mode, dragging empty chrome is suppressed.
    postMessage.mockClear();
    document.documentElement.dataset.fullscreen = "true";
    fireEvent.mouseDown(header, { button: 0, detail: 1 });
    expect(postMessage).not.toHaveBeenCalled();
  });
});

describe("svWave zoom region retention & scrollbar invariants", () => {
  it("zoomBy preserves zoomed region instead of snapping back to 0ns when C1=0", async () => {
    const store = useStudioStore.getState();
    await store.init();

    // Zoom into [20, 44] while C1 sits at 0ns (outside the zoomed window).
    await useStudioStore.getState().focusTime(20, 44, 0, null);
    let vp = useStudioStore.getState().workspace!.ui_state.viewport;
    expect(vp.t_start).toBe(20);
    expect(vp.t_end).toBe(44);

    // Clicking Zoom In (+) twice must stay centered around ~32ns and NEVER snap to 0ns.
    await useStudioStore.getState().zoomBy(0.65);
    vp = useStudioStore.getState().workspace!.ui_state.viewport;
    expect(vp.t_start).toBeGreaterThan(20);
    expect(vp.t_end).toBeLessThan(44);
    expect((vp.t_start + vp.t_end) / 2).toBeGreaterThanOrEqual(28);
    expect((vp.t_start + vp.t_end) / 2).toBeLessThanOrEqual(36);

    await useStudioStore.getState().zoomBy(0.65);
    const vp2 = useStudioStore.getState().workspace!.ui_state.viewport;
    expect(vp2.t_start).toBeGreaterThanOrEqual(vp.t_start);
    expect(vp2.t_end).toBeLessThanOrEqual(vp.t_end);

    // Zooming Out (-) expands around the zoomed region rather than jumping to 0ns.
    await useStudioStore.getState().zoomBy(1.5);
    const vp3 = useStudioStore.getState().workspace!.ui_state.viewport;
    expect(vp3.t_start).toBeGreaterThan(10);
    expect(vp3.t_end - vp3.t_start).toBeGreaterThan(vp2.t_end - vp2.t_start);

    // Even from full view [0, endMax] with C1 pinned at 0ns, clicking + zooms centered
    // instead of pinning the viewport to 0ns.
    const endMax = useStudioStore.getState().workspace!.end_time;
    await useStudioStore.getState().focusTime(0, endMax, 0, null);
    await useStudioStore.getState().zoomBy(0.65);
    const centered = useStudioStore.getState().workspace!.ui_state.viewport;
    expect(centered.t_start).toBeGreaterThan(0);
    expect(centered.t_end).toBeLessThan(endMax);
  });

  it("renders horizontal timeline scrollbar and pans cleanly via buttons and horizontal wheel", () => {
    const ws = createMockWorkspace("x-origin");
    ws.end_time = 100;
    ws.ui_state.viewport = { t_start: 20, t_end: 40, cursor_primary: 30, cursor_secondary: null };
    const wave = createMockWaveformWindow(ws);
    wave.end_time = 100;
    wave.t_start = 20;
    wave.t_end = 40;

    const onFocusTime = vi.fn();
    const onZoomBy = vi.fn();

    render(
      <TraceView
        waveform={wave}
        annotations={[]}
        selectedSignal={null}
        radix="hex"
        theme="graphite-mono-light"
        onSelectSignal={() => {}}
        onFocusTime={onFocusTime}
        onZoomBy={onZoomBy}
        onReorderSignal={() => {}}
        onRemoveSignal={() => {}}
        onRunCone={() => {}}
        onRunXOrigin={() => {}}
        onOpenForce={() => {}}
      />,
    );

    const hscroll = screen.getByTestId("wave-hscroll");
    expect(hscroll.textContent).toContain("5.0×");

    const thumb = screen.getByTestId("wave-hscroll-thumb");
    expect(thumb.style.width).toBe("20%");
    expect(thumb.style.left).toBe("20%");

    // Pan right button preserves exact span (20) and advances t_start.
    fireEvent.click(screen.getByTestId("wave-hscroll-right"));
    expect(onFocusTime).toHaveBeenLastCalledWith(25, 45, 30, null);

    // Pan left button preserves exact span (20) and decreases t_start.
    fireEvent.click(screen.getByTestId("wave-hscroll-left"));
    expect(onFocusTime).toHaveBeenLastCalledWith(15, 35, 30, null);

    // Horizontal trackpad wheel (deltaX > deltaY) pans without zooming.
    onFocusTime.mockClear();
    onZoomBy.mockClear();
    const canvas = screen.getByTestId("wave-canvas");
    canvas.dispatchEvent(new WheelEvent("wheel", { deltaX: 120, deltaY: 0, bubbles: true, cancelable: true }));
    expect(onZoomBy).not.toHaveBeenCalled();
    expect(onFocusTime).toHaveBeenCalledTimes(1);
    const [ns, ne] = onFocusTime.mock.calls[0];
    expect(ns).toBeGreaterThan(20);
    expect(ne - ns).toBe(20);
  });
});

describe("svSource breakpoint scroll-preservation invariant", () => {
  it("does not scroll back to focusLine when toggling breakpoints or moving C1", () => {
    const scrollSpy = vi.spyOn(EditorView, "scrollIntoView");
    const longSource = Array.from({ length: 80 }, (_, i) => `  // line ${i + 1}: logic sig_${i};`).join("\n");

    const { rerender } = render(
      <SourceView
        file="design.sv"
        text={longSource}
        focusLine={1}
        sourceFiles={["design.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        breakpoints={[]}
        c1={0}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={() => {}}
      />,
    );

    // Initial focus scrolls once to line 1.
    expect(scrollSpy).toHaveBeenCalledTimes(1);
    scrollSpy.mockClear();

    // Adding a breakpoint at line 55 while focusLine stays 1 MUST NOT trigger scrollIntoView.
    rerender(
      <SourceView
        file="design.sv"
        text={longSource}
        focusLine={1}
        sourceFiles={["design.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        breakpoints={[
          {
            id: 1,
            kind: "line",
            enabled: true,
            file: "design.sv",
            line: 55,
            signal: null,
            condition_value: null,
            time: null,
            hit_count: 0,
          },
        ]}
        c1={0}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={() => {}}
      />,
    );
    expect(scrollSpy).not.toHaveBeenCalled();

    // Scrubbing cursor C1 in svWave MUST NOT hijack svSource scroll position either.
    rerender(
      <SourceView
        file="design.sv"
        text={longSource}
        focusLine={1}
        sourceFiles={["design.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        breakpoints={[
          {
            id: 1,
            kind: "line",
            enabled: true,
            file: "design.sv",
            line: 55,
            signal: null,
            condition_value: null,
            time: null,
            hit_count: 0,
          },
        ]}
        c1={40}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={() => {}}
      />,
    );
    expect(scrollSpy).not.toHaveBeenCalled();

    // Explicitly jumping focusLine to 55 DOES scroll to line 55.
    rerender(
      <SourceView
        file="design.sv"
        text={longSource}
        focusLine={55}
        sourceFiles={["design.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        breakpoints={[
          {
            id: 1,
            kind: "line",
            enabled: true,
            file: "design.sv",
            line: 55,
            signal: null,
            condition_value: null,
            time: null,
            hit_count: 0,
          },
        ]}
        c1={40}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={() => {}}
      />,
    );
    expect(scrollSpy).toHaveBeenCalledTimes(1);
  });
});

describe("svWave hierarchical signal groups & nested subgroups", () => {
  it("renders nested subgroups with recursive counts, cascades parent collapse, and roundtrips .svppw", async () => {
    const store = useStudioStore.getState();
    await store.init();
    const sigs = useStudioStore.getState().workspace!.ui_state.watched_signals;
    expect(sigs.length).toBeGreaterThanOrEqual(3);

    const parentId = useStudioStore.getState().createTraceGroup("PD_DSP", sigs[0]);
    const subId = useStudioStore.getState().createTraceGroup("Retained State", sigs[1], parentId);
    expect(useStudioStore.getState().traceGroups.find((g) => g.id === subId)?.parentId).toBe(
      parentId,
    );

    const wave = useStudioStore.getState().waveform!;
    const renderWave = () => {
      const s = useStudioStore.getState();
      return render(
        <TraceView
          waveform={wave}
          annotations={[]}
          selectedSignal={null}
          radix="hex"
          theme="graphite-mono-light"
          traceGroups={s.traceGroups}
          traceSignalConfigs={s.traceSignalConfigs}
          onSelectSignal={() => {}}
          onFocusTime={() => {}}
          onZoomBy={() => {}}
          onRemoveSignal={() => {}}
          onRunCone={() => {}}
          onRunXOrigin={() => {}}
          onCreateGroup={(nm, initSig, pid) => s.createTraceGroup(nm, initSig, pid)}
          onToggleGroup={(id) => s.toggleTraceGroup(id)}
          onDeleteGroup={(id) => s.deleteTraceGroup(id)}
          onAssignSignalGroup={(p, gid) => s.assignSignalToGroup(p, gid)}
        />,
      );
    };

    const { rerender } = renderWave();
    const parentRow = screen.getByTestId(`trace-group-${parentId}`);
    const subRow = screen.getByTestId(`trace-group-${subId}`);
    expect(parentRow.getAttribute("data-group-depth")).toBe("0");
    expect(subRow.getAttribute("data-group-depth")).toBe("1");
    expect(parentRow.textContent).toContain("(2)");
    expect(subRow.textContent).toContain("(1)");
    expect(screen.getByTestId(`trace-row-${sigs[1]}`)).toBeTruthy();

    // Collapsing parent hides both child subgroup and nested signals.
    useStudioStore.getState().toggleTraceGroup(parentId);
    const sCollapsed = useStudioStore.getState();
    rerender(
      <TraceView
        waveform={wave}
        annotations={[]}
        selectedSignal={null}
        radix="hex"
        theme="graphite-mono-light"
        traceGroups={sCollapsed.traceGroups}
        traceSignalConfigs={sCollapsed.traceSignalConfigs}
        onSelectSignal={() => {}}
        onFocusTime={() => {}}
        onZoomBy={() => {}}
        onRemoveSignal={() => {}}
        onRunCone={() => {}}
        onRunXOrigin={() => {}}
      />,
    );
    expect(screen.queryByTestId(`trace-group-${subId}`)).toBeNull();
    expect(screen.queryByTestId(`trace-row-${sigs[1]}`)).toBeNull();

    // .svppw serialization & reload preserves parentId hierarchy.
    const serialized = JSON.stringify(useStudioStore.getState().serializeSvppwLayout());
    useStudioStore.getState().deleteTraceGroup(parentId);
    expect(useStudioStore.getState().traceGroups).toHaveLength(0);
    await useStudioStore.getState().loadSvppwLayout(serialized);
    const restored = useStudioStore.getState().traceGroups;
    expect(restored).toHaveLength(2);
    expect(restored.find((g) => g.id === subId)?.parentId).toBe(parentId);
  });
});

describe("WaveDrom-inspired overlays: auto-causal arrows, manual relations, ref-clock, time folds & diagram patches", () => {
  it("composes, mixes, updates, and persists relations, ref-clock, and time folds via applyWaveDiagramPatch and .svppw", async () => {
    const {
      createTimelineProjection,
      deriveCausalRelations,
      extractClockEdges,
      countClockCyclesBetween,
    } = await import("../waveform/diagramOverlays");

    const store = useStudioStore.getState();
    await store.init();
    const wave = useStudioStore.getState().waveform!;
    const sigs = wave.rows.map((r) => r.path);
    expect(sigs.length).toBeGreaterThanOrEqual(3);

    // 1. Dead-zone time folding compresses [40..80] into a compact break glyph and roundtrips xToTime/timeToX
    const proj = createTimelineProjection(0, 140, 700, [{ id: "f1", tStart: 40, tEnd: 80, label: "idle" }]);
    expect(proj.visibleFolds).toHaveLength(1);
    const xBefore = proj.timeToX(40);
    const xAfter = proj.timeToX(80);
    expect(xAfter - xBefore).toBeLessThanOrEqual(24);
    expect(Math.abs(proj.xToTime(proj.timeToX(20)) - 20)).toBeLessThan(0.5);
    expect(Math.abs(proj.xToTime(proj.timeToX(110)) - 110)).toBeLessThan(0.5);

    // 2. Reference clock edge extraction & cycle counting
    const clkRow = wave.rows.find((r) => r.name === "clk") ?? wave.rows[0];
    const edges = extractClockEdges(clkRow, "posedge");
    expect(edges.length).toBeGreaterThan(2);
    const cyc = countClockCyclesBetween(edges[0], edges[2], edges);
    expect(cyc).toBe(2);

    // 3. Auto-causal arrows derived from evidence cone
    const autoArrows = deriveCausalRelations(
      useStudioStore.getState().workspace?.last_evidence,
      null,
      new Set(sigs),
    );
    expect(autoArrows.length).toBeGreaterThanOrEqual(1);
    expect(autoArrows[0].source).toBe("causal");

    // 4. Promptable composable applyWaveDiagramPatch (merge, mix, remove, clear)
    await useStudioStore.getState().applyWaveDiagramPatch({
      op: "merge",
      refClock: { signal: clkRow.path, edge: "posedge", showEdgeArrows: true, showCycleRuler: true },
      relations: [
        {
          id: "r-setup",
          fromSignal: sigs[0],
          fromTime: 10,
          toSignal: sigs[1],
          toTime: 30,
          style: "spline",
          label: "req ~> ack ({dt})",
          color: "rose",
        },
      ],
      timeFolds: [{ id: "fold-1", tStart: 50, tEnd: 80, label: "sleep" }],
    });

    let st = useStudioStore.getState();
    expect(st.refClock?.signal).toBe(clkRow.path);
    expect(st.waveRelations).toHaveLength(1);
    expect(st.waveTimeFolds).toHaveLength(1);

    // Mix in a second orthogonal arrow without clobbering the first
    await useStudioStore.getState().applyWaveDiagramPatch({
      op: "merge",
      relations: [
        {
          id: "r-lat",
          fromSignal: sigs[1],
          fromTime: 30,
          toSignal: sigs[2],
          toTime: 50,
          style: "span",
          color: "emerald",
        },
      ],
    });
    st = useStudioStore.getState();
    expect(st.waveRelations).toHaveLength(2);

    // .svppw roundtrip preserves relations, timeFolds, refClock, showCausalArrows
    const layoutJson = JSON.stringify(st.serializeSvppwLayout());
    await useStudioStore.getState().applyWaveDiagramPatch({ op: "clear" });
    expect(useStudioStore.getState().waveRelations).toHaveLength(0);
    expect(useStudioStore.getState().waveTimeFolds).toHaveLength(0);
    expect(useStudioStore.getState().refClock).toBeNull();

    await useStudioStore.getState().loadSvppwLayout(layoutJson);
    const restored = useStudioStore.getState();
    expect(restored.waveRelations).toHaveLength(2);
    expect(restored.waveTimeFolds).toHaveLength(1);
    expect(restored.refClock?.signal).toBe(clkRow.path);
  });

  it("renders dedicated vertical scrollbar and draws scrolled bottom signals inside virtualized viewport", () => {
    // Regression test for svWave Flexbox stretch + overflow:hidden blanking signals below initial viewport
    const templateRow = createMockWaveformWindow(createMockWorkspace("x-origin")).rows[0];
    const manyRows: SignalTraceRow[] = Array.from({ length: 45 }, (_, i) => ({
      ...templateRow,
      path: `soc.sig_${i}`,
      name: `sig_${i}`,
      scope: "soc",
      width: 1,
      signed: false,
      value_at_c1: i % 2 === 0 ? "1'b1" : "1'b0",
      has_x_at_c1: false,
      has_z_at_c1: false,
      in_cone: false,
      segments: [
        {
          t_start: 0,
          t_end: 50,
          value: "1'b0",
          hex: "0",
          bin: "0",
          dec: "0",
          signed_dec: "0",
          bit4: "0",
          has_x: false,
          has_z: false,
          forced: false,
        },
        {
          t_start: 50,
          t_end: 100,
          value: "1'b1",
          hex: "1",
          bin: "1",
          dec: "1",
          signed_dec: "1",
          bit4: "1",
          has_x: false,
          has_z: false,
          forced: false,
        },
      ],
    }));

    const { getByTestId } = render(
      <TraceView
        waveform={{
          t_start: 0,
          t_end: 100,
          end_time: 100,
          cursor_primary: 50,
          cursor_secondary: null,
          rows: manyRows,
        }}
        annotations={[]}
        radix="hex"
        theme="graphite-mono-light"
        selectedSignal={null}
        onSelectSignal={() => {}}
        onFocusTime={() => {}}
        onZoomBy={() => {}}
        onRemoveSignal={() => {}}
        onRunCone={() => {}}
        onRunXOrigin={() => {}}
      />,
    );

    expect(getByTestId("wave-vscroll")).toBeTruthy();
    expect(getByTestId("wave-vscroll-up")).toBeTruthy();
    expect(getByTestId("wave-vscroll-down")).toBeTruthy();
    expect(getByTestId("wave-vscroll-thumb")).toBeTruthy();

    // Verify canvasRenderer virtualizes to viewportH=360 and paints bottom rows at scrollTop=900
    const drawnYs: number[] = [];
    const mockCtx = {
      save() {},
      restore() {},
      setTransform() {},
      beginPath() {},
      rect() {},
      clip() {},
      closePath() {},
      fillRect() {},
      strokeRect() {},
      moveTo(_x: number, y: number) {
        drawnYs.push(y);
      },
      lineTo(_x: number, y: number) {
        drawnYs.push(y);
      },
      stroke() {},
      fill() {},
      fillText() {},
      setLineDash() {},
      measureText: (t: string) => ({ width: t.length * 6 }),
    };
    const fakeCanvas = {
      width: 0,
      height: 0,
      getContext: () => mockCtx,
    } as unknown as HTMLCanvasElement;

    const displayRows: DisplayRow[] = manyRows.map((row, i) => ({
      kind: "signal",
      row,
      cfg: {},
      isExpanded: false,
      rawIndex: i,
      height: 30,
      y: RULER_H + i * 30,
    }));
    const totalH = RULER_H + manyRows.length * 30 + 8; // 1384px

    renderWaveformCanvas({
      canvas: fakeCanvas,
      canvasW: 640,
      totalH,
      scrollTop: 900,
      viewportH: 360,
      displayRows,
      annotations: [],
      markers: [],
      tStart: 0,
      tEnd: 100,
      c1: 50,
      c2: null,
      radix: "hex",
      theme: "graphite-mono-light",
      timescale: {
        timeunit_exp: -9,
        timeprecision_exp: -9,
        time_precision_step: 1,
        time_unit_label: "ns",
        timescale_str: "1ns / 1ns",
      },
      hover: null,
    });

    // Backing store height is clamped to viewportH (360 * dpr), not unbounded 1384px
    expect(fakeCanvas.height).toBe(360);
    // Scrolled bottom lanes (rows 30..41) must have drawn waveform vertices inside [RULER_H, 360]
    const laneVertices = drawnYs.filter((y) => y > RULER_H + 5 && y < 355);
    expect(laneVertices.length).toBeGreaterThan(20);
  });
});
