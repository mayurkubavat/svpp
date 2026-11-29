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
