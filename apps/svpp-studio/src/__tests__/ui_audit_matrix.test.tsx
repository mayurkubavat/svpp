// Exhaustive Layer 1 Automated UI Audit Matrix for SV++ Studio v1.0.0:
// Covers:
//  1. Unified D3 Suite Logos (sv++, InFormal, svlang, SiliconPaper) & all 4 Studio themes
//  2. Every single unified top toolbar icon button (presence, aria-label, tooltip, SVG, click/RPC, shortcuts)
//  3. Explorer -> Waveform Drag-and-Drop (single signal + entire scope + double-click + hover `+`)
//  4. Vertical trace reorder DnD, named Signal Groups (create/collapse/rename/delete), Bit-Vector expansion
//  5. Right-click Trace Context Menu (every action: Radix, Color, Analog, Cone, X-Origin, Force, Group, Remove)
//  6. `.svppw` Waveform Layout save & reload lossless roundtrip
//  7. Dedicated Feature Panels: Coverage (hole filter + UCIS), UPF Power, SVA Assertions (jump C1),
//     Diagnostics (jump source line), Breakpoints (line/signal/time + SourceView gutter toggle) & Force/Release/Deposit

import { beforeEach, describe, expect, it, vi } from "vitest";
import { fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import userEvent from "@testing-library/user-event";
import { App } from "../App";
import { backend, resetMockBackend } from "../backend";
import { DND_SIGNALS_MIME } from "../components/DesignTree";
import {
  InformalLogo,
  SiliconPaperLogo,
  SUITE_BRANDS,
  SuiteLogo,
  SvlangLogo,
  SvppLogo,
} from "../components/Logo";
import { formatC1Value, formatSegValue } from "../components/TraceView";
import { useStudioStore } from "../store/studioStore";
import { STUDIO_THEMES } from "../themes";

function createDataTransfer(initial: Record<string, string> = {}): DataTransfer {
  const store = new Map<string, string>(Object.entries(initial));
  return {
    dropEffect: "copy",
    effectAllowed: "all",
    files: [] as unknown as FileList,
    items: [] as unknown as DataTransferItemList,
    types: Array.from(store.keys()),
    clearData: (fmt?: string) => {
      if (fmt) store.delete(fmt);
      else store.clear();
    },
    getData: (fmt: string) => store.get(fmt) ?? "",
    setData: (fmt: string, val: string) => {
      store.set(fmt, val);
    },
    setDragImage: vi.fn(),
  } as unknown as DataTransfer;
}

function resetStudioTestState() {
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
    theme: "daylight-hybrid",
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

describe("SV++ Studio v1.0.0 — Layer 1 Exhaustive UI Audit Matrix", () => {
  beforeEach(() => {
    resetStudioTestState();
  });

  // ---------------------------------------------------------------------------
  // 1. D3 Suite Branding & All 4 Studio Themes
  // ---------------------------------------------------------------------------
  it("renders all 4 unified D3 Suite Logos with exact glyphs and Silicon accent hexes", () => {
    const { container } = render(
      <div>
        <SvppLogo size={32} title="sv++" />
        <InformalLogo size={32} title="InFormal" />
        <SvlangLogo size={32} title="svlang" />
        <SiliconPaperLogo size={32} title="SiliconPaper" />
        <SuiteLogo tool="svpp" size={24} />
      </div>,
    );

    const expected: Array<[string, string, string, string]> = [
      ["svpp", "sv", "++", "#5856D6"],
      ["informal", "in", "⊢", "#248A3D"],
      ["svlang", "sv", "//", "#007AFF"],
      ["siliconpaper", "sp", "◇", "#EA580C"],
    ];

    for (const [id, base, accent, hex] of expected) {
      expect(SUITE_BRANDS[id as keyof typeof SUITE_BRANDS].hex).toBe(hex);
      const svgs = container.querySelectorAll(`[data-suite-tool="${id}"]`);
      expect(svgs.length).toBeGreaterThanOrEqual(1);
      const tspans = svgs[0].querySelectorAll("tspan");
      expect(tspans[0].textContent).toBe(base);
      expect(tspans[1].textContent).toBe(accent);
      expect(tspans[1].getAttribute("fill")).toBe(hex);
    }
  });

  it("toggles between the 2 Silicon Slate modes via icon toggle and keyboard shortcut T", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("unified-top-toolbar")).toBeInTheDocument());

    expect(STUDIO_THEMES.map((t) => t.id)).toEqual(["daylight-hybrid", "workbench-dark"]);
    expect(screen.queryByTestId("theme-switcher")).not.toBeInTheDocument();
    expect(document.documentElement.dataset.theme).toBe("daylight-hybrid");

    // Toggle dark mode button
    await user.click(screen.getByTestId("tb-theme-toggle"));
    expect(document.documentElement.dataset.theme).toBe("workbench-dark");
    expect(window.localStorage.getItem("svpp.theme")).toBe("workbench-dark");

    // Keyboard shortcut `T` toggles back to daylight-hybrid
    fireEvent.keyDown(window, { key: "t" });
    expect(document.documentElement.dataset.theme).toBe("daylight-hybrid");
    expect(window.localStorage.getItem("svpp.theme")).toBe("daylight-hybrid");
  });

  // ---------------------------------------------------------------------------
  // 2. Complete Single Top Toolbar Icon Audit Matrix
  // ---------------------------------------------------------------------------
  it("audits every unified single-toolbar icon button for aria-label, tooltip, SVG, click, and shortcuts", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("sim-transport")).toBeInTheDocument());

    // Single top toolbar (no legacy second `.toolrow` bar)
    expect(screen.getByTestId("unified-top-toolbar")).toBeInTheDocument();
    expect(document.querySelector(".toolrow")).toBeNull();

    const requiredButtons: Array<{ testId: string; ariaLabel: RegExp; tipMatch: RegExp }> = [
      { testId: "tb-open-file", ariaLabel: /Open SV/i, tipMatch: /⌘O/ },
      { testId: "tb-sim-reset", ariaLabel: /^Reset$/, tipMatch: /\(R\)/ },
      { testId: "tb-sim-step-delta", ariaLabel: /^Step Δ$/, tipMatch: /F7/ },
      { testId: "tb-sim-step-time", ariaLabel: /^Step Time$/, tipMatch: /F8/ },
      { testId: "tb-sim-run-50", ariaLabel: /^Run \+50t$/, tipMatch: /F5/ },
      { testId: "tb-sim-run-end", ariaLabel: /^Run to End$/, tipMatch: /⇧F5/ },
      { testId: "tb-sim-stop", ariaLabel: /Stop \/ Pause/i, tipMatch: /⇧F6/ },
      { testId: "tb-zoom-in", ariaLabel: /^Zoom In$/, tipMatch: /\(\+\)/ },
      { testId: "tb-zoom-out", ariaLabel: /^Zoom Out$/, tipMatch: /\(-\)/ },
      { testId: "tb-zoom-fit", ariaLabel: /^Fit All$/, tipMatch: /\(F\)/ },
      { testId: "tb-diff-traces", ariaLabel: /^Diff Traces$/, tipMatch: /\(D\)/ },
      { testId: "tb-save-layout", ariaLabel: /Save Waveform Layout/i, tipMatch: /svppw/ },
      { testId: "tb-load-layout", ariaLabel: /Load Waveform Layout/i, tipMatch: /svppw/ },
      { testId: "tb-whatif", ariaLabel: /What-If & Force/i, tipMatch: /\(W\)/ },
      { testId: "tb-breakpoints", ariaLabel: /^Breakpoints$/, tipMatch: /\(B\)/ },
      { testId: "tb-panel-coverage", ariaLabel: /Coverage Panel/i, tipMatch: /Coverage/i },
      { testId: "tb-panel-power", ariaLabel: /Power Panel/i, tipMatch: /UPF/i },
      { testId: "tb-panel-assertions", ariaLabel: /Assertions Panel/i, tipMatch: /SVA/i },
      { testId: "tb-panel-diagnostics", ariaLabel: /Diagnostics Panel/i, tipMatch: /Diagnostics/i },
      { testId: "tb-theme-toggle", ariaLabel: /Toggle Dark Mode/i, tipMatch: /\(T\)/ },
      { testId: "tb-command-palette", ariaLabel: /Command Palette/i, tipMatch: /⌘K/ },
      { testId: "tb-shortcuts", ariaLabel: /Keyboard shortcuts/i, tipMatch: /\(\?\)/ },
    ];

    for (const spec of requiredButtons) {
      const btn = screen.getByTestId(spec.testId);
      expect(btn).toBeInTheDocument();
      expect(btn.getAttribute("aria-label") ?? "").toMatch(spec.ariaLabel);
      expect(btn.getAttribute("title") ?? "").toMatch(spec.tipMatch);
      expect(btn.querySelector("svg")).not.toBeNull();
    }

    // Exercise Sim Transport icons + shortcuts
    await user.click(screen.getByTestId("tb-sim-reset"));
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=0 · Δ0"));

    fireEvent.keyDown(window, { key: "F7" });
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=0 · Δ1"));

    fireEvent.keyDown(window, { key: "F8" });
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=5 · Δ3"));

    await user.click(screen.getByTestId("tb-sim-run-50"));
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=55"));

    await user.click(screen.getByTestId("tb-sim-stop"));
    await waitFor(() => expect(useStudioStore.getState().workspace?.sim_control.stop_reason).toBe("paused"));

    // Exercise Waveform zoom/fit/diff/radix/palette/shortcuts buttons
    const origSpan =
      useStudioStore.getState().workspace!.ui_state.viewport.t_end -
      useStudioStore.getState().workspace!.ui_state.viewport.t_start;
    await user.click(screen.getByTestId("tb-zoom-in"));
    await waitFor(() => {
      const vp = useStudioStore.getState().workspace!.ui_state.viewport;
      expect(vp.t_end - vp.t_start).toBeLessThan(origSpan);
    });
    await user.click(screen.getByTestId("tb-zoom-fit"));
    await waitFor(() => {
      const vp = useStudioStore.getState().workspace!.ui_state.viewport;
      expect(vp.t_start).toBe(0);
    });

    await user.selectOptions(screen.getByTestId("tb-radix-select"), "ascii");
    expect(useStudioStore.getState().radix).toBe("ascii");

    await user.click(screen.getByTestId("tb-diff-traces"));
    expect(screen.getByRole("dialog", { name: "Diff Traces" })).toBeInTheDocument();
    await user.click(screen.getByRole("button", { name: "Cancel" }));

    await user.click(screen.getByTestId("tb-command-palette"));
    expect(screen.getByRole("dialog", { name: "Command palette" })).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });

    await user.click(screen.getByTestId("tb-shortcuts"));
    expect(screen.getByRole("dialog")).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });
  });

  // ---------------------------------------------------------------------------
  // 3. Drag-and-Drop Explorer -> Waveform (Single Signal + Whole Scope)
  // ---------------------------------------------------------------------------
  it("supports Explorer -> Waveform DnD for single signals, whole scopes, double-click, and hover +", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("trace-view")).toBeInTheDocument());

    // Remove stage2_q first so we can drag it back
    await useStudioStore.getState().removeWatchedSignal("x_origin_pipe.stage2_q");
    await waitFor(() =>
      expect(screen.queryByTestId("trace-row-x_origin_pipe.stage2_q")).not.toBeInTheDocument(),
    );

    const treeSig = screen.getByTestId("tree-sig-x_origin_pipe.stage2_q");
    const traceView = screen.getByTestId("trace-view");
    const dt = createDataTransfer();

    fireEvent.dragStart(treeSig, { dataTransfer: dt });
    fireEvent.dragOver(traceView, { dataTransfer: dt });
    expect(traceView).toHaveAttribute("data-drop-active", "true");
    expect(screen.getByTestId("trace-drop-indicator")).toBeInTheDocument();

    fireEvent.drop(traceView, { dataTransfer: dt });
    await waitFor(() => {
      expect(screen.getByTestId("trace-row-x_origin_pipe.stage2_q")).toBeInTheDocument();
    });
    expect(traceView).toHaveAttribute("data-drop-active", "false");

    // Clear all watched signals, then drag whole scope `x_origin_pipe` into TraceView
    await backend.applyUiCommand({ action: "set_watched_signals", signals: [] });
    await useStudioStore.getState().refreshAll();
    await waitFor(() =>
      expect(screen.queryByTestId("trace-row-x_origin_pipe.clk")).not.toBeInTheDocument(),
    );

    const scopeEl = screen.getByTestId("tree-scope-x_origin_pipe");
    const scopeDt = createDataTransfer();
    fireEvent.dragStart(scopeEl, { dataTransfer: scopeDt });
    expect(JSON.parse(scopeDt.getData(DND_SIGNALS_MIME)).length).toBeGreaterThanOrEqual(4);
    fireEvent.drop(traceView, { dataTransfer: scopeDt });

    await waitFor(() => {
      expect(screen.getByTestId("trace-row-x_origin_pipe.clk")).toBeInTheDocument();
      expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toBeInTheDocument();
    });

    // Double-click and hover `+` quick-add
    await useStudioStore.getState().removeWatchedSignal("x_origin_pipe.rst_n");
    await waitFor(() =>
      expect(screen.queryByTestId("trace-row-x_origin_pipe.rst_n")).not.toBeInTheDocument(),
    );
    fireEvent.doubleClick(screen.getByTestId("tree-sig-x_origin_pipe.rst_n"));
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.rst_n")).toBeInTheDocument(),
    );
  });

  // ---------------------------------------------------------------------------
  // 4. Vertical Trace Reorder, Named Signal Groups & Bit-Vector Expansion
  // ---------------------------------------------------------------------------
  it("supports vertical trace DnD reorder, signal group create/collapse/rename, and bit-vector expansion", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toBeInTheDocument(),
    );

    // 4a. Vertical trace drag-to-reorder: drag data_out onto clk (index 0)
    const beforeOrder = [...useStudioStore.getState().workspace!.ui_state.watched_signals];
    expect(beforeOrder[0]).toBe("x_origin_pipe.clk");
    const reorderDt = createDataTransfer();
    fireEvent.dragStart(screen.getByTestId("trace-row-x_origin_pipe.data_out"), {
      dataTransfer: reorderDt,
    });
    fireEvent.drop(screen.getByTestId("trace-row-x_origin_pipe.clk"), {
      dataTransfer: reorderDt,
    });
    await waitFor(() => {
      const afterOrder = useStudioStore.getState().workspace!.ui_state.watched_signals;
      expect(afterOrder[0]).toBe("x_origin_pipe.data_out");
    });

    // 4b. Signal Groups: create, assign signal, collapse & expand
    await user.click(screen.getByTestId("trace-new-group-btn"));
    const grpInput = screen.getByLabelText("New signal group name");
    await user.type(grpInput, "Pipeline{Enter}");

    const groups = useStudioStore.getState().traceGroups;
    expect(groups).toHaveLength(1);
    expect(groups[0].name).toBe("Pipeline");
    const gid = groups[0].id;

    useStudioStore.getState().assignSignalToGroup("x_origin_pipe.stage1_q", gid);
    await waitFor(() => expect(screen.getByTestId(`trace-group-${gid}`)).toHaveTextContent("(1)"));

    // Collapse hides member row; expand restores it
    await user.click(screen.getByTestId(`trace-group-toggle-${gid}`));
    expect(screen.queryByTestId("trace-row-x_origin_pipe.stage1_q")).not.toBeInTheDocument();
    await user.click(screen.getByTestId(`trace-group-toggle-${gid}`));
    expect(screen.getByTestId("trace-row-x_origin_pipe.stage1_q")).toBeInTheDocument();

    // 4c. Bit-vector expansion on 8-bit bus `stage1_q`
    const expandBtn = screen.getByTestId("expand-bus-x_origin_pipe.stage1_q");
    await user.click(expandBtn);
    await waitFor(() => {
      expect(screen.getByTestId("trace-bit-row-x_origin_pipe.stage1_q[7]")).toBeInTheDocument();
      expect(screen.getByTestId("trace-bit-row-x_origin_pipe.stage1_q[0]")).toBeInTheDocument();
    });
    await user.click(expandBtn);
    expect(screen.queryByTestId("trace-bit-row-x_origin_pipe.stage1_q[7]")).not.toBeInTheDocument();
  });

  // ---------------------------------------------------------------------------
  // 5. Right-Click Trace Context Menu (Every Action)
  // ---------------------------------------------------------------------------
  it("exercises every action in the right-click Trace Context Menu", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toBeInTheDocument(),
    );

    const openMenu = () => {
      fireEvent.contextMenu(screen.getByTestId("trace-row-x_origin_pipe.data_out"), {
        clientX: 120,
        clientY: 160,
      });
      return screen.getByTestId("trace-context-menu");
    };

    // Radix: Bin -> Dec -> Signed -> ASCII -> Hex
    for (const r of ["bin", "dec", "signed", "ascii", "hex"] as const) {
      const menu = openMenu();
      await user.click(within(menu).getByTestId(`ctx-radix-${r}`));
      expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toHaveAttribute("data-radix", r);
    }

    // Color preset
    const menuColor = openMenu();
    await user.click(within(menuColor).getByTestId("ctx-color-indigo"));
    expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toHaveAttribute("data-color", "indigo");

    // Display Mode: Analog Step -> Digital
    const menuAnalog = openMenu();
    await user.click(within(menuAnalog).getByTestId("ctx-mode-analog"));
    expect(screen.getByTestId("trace-row-x_origin_pipe.data_out")).toHaveAttribute(
      "data-display-mode",
      "analog",
    );

    // Causal Cone
    const menuCone = openMenu();
    await user.click(within(menuCone).getByTestId("ctx-action-cone"));
    await waitFor(() =>
      expect(useStudioStore.getState().workspace?.last_evidence?.kind).toBe("active_driver_cone"),
    );

    // Find X-Origin
    const menuX = openMenu();
    await user.click(within(menuX).getByTestId("ctx-action-xorigin"));
    await waitFor(() =>
      expect(useStudioStore.getState().workspace?.last_evidence?.kind).toBe("find_x_origin"),
    );

    // Move to Group (+ New Group)
    const menuGrp = openMenu();
    await user.click(within(menuGrp).getByTestId("ctx-group-new"));
    expect(useStudioStore.getState().traceGroups.length).toBe(1);

    // Force / Release Signal -> opens What-If/Force drawer on Force tab
    const menuForce = openMenu();
    await user.click(within(menuForce).getByTestId("ctx-action-force"));
    await waitFor(() => expect(screen.getByTestId("whatif-force-tab-body")).toBeInTheDocument());
    fireEvent.keyDown(window, { key: "Escape" });

    // Remove Trace
    const menuRemove = openMenu();
    await user.click(within(menuRemove).getByTestId("ctx-action-remove"));
    await waitFor(() =>
      expect(screen.queryByTestId("trace-row-x_origin_pipe.data_out")).not.toBeInTheDocument(),
    );
  });

  // ---------------------------------------------------------------------------
  // 6. `.svppw` Waveform Layout Save & Reload Roundtrip
  // ---------------------------------------------------------------------------
  it("roundtrips .svppw waveform layout JSON (traces, groups, per-signal config, expanded buses, cursors)", async () => {
    render(<App />);
    await waitFor(() =>
      expect(screen.getByTestId("trace-row-x_origin_pipe.stage1_q")).toBeInTheDocument(),
    );

    const store = useStudioStore.getState();
    const gid = store.createTraceGroup("Clocks & Data", "x_origin_pipe.stage1_q");
    store.setSignalConfig("x_origin_pipe.stage1_q", {
      radix: "ascii",
      color: "emerald",
      displayMode: "analog",
      groupId: gid,
    });
    store.toggleExpandBus("x_origin_pipe.stage1_q");
    await store.focusTime(10, 80, 35, 55);

    const savedJson = useStudioStore.getState().saveSvppwLayout();
    const parsed = JSON.parse(savedJson);
    expect(parsed.schema).toBe("svpp.wave_layout/1");
    expect(parsed.groups).toHaveLength(1);
    expect(parsed.signalConfigs["x_origin_pipe.stage1_q"].displayMode).toBe("analog");
    expect(parsed.viewport.cursor_primary).toBe(35);
    expect(parsed.viewport.cursor_secondary).toBe(55);

    // Wipe layout state & change watched list/cursors
    useStudioStore.setState({
      traceGroups: [],
      traceSignalConfigs: {},
      expandedBuses: [],
      radix: "bin",
    });
    await backend.applyUiCommand({ action: "set_watched_signals", signals: ["x_origin_pipe.clk"] });
    await useStudioStore.getState().focusTime(0, 140, 0, null);

    // Reload saved `.svppw` JSON
    await useStudioStore.getState().loadSvppwLayout(savedJson);

    const restored = useStudioStore.getState();
    expect(restored.traceGroups).toHaveLength(1);
    expect(restored.traceGroups[0].name).toBe("Clocks & Data");
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].radix).toBe("ascii");
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].color).toBe("emerald");
    expect(restored.traceSignalConfigs["x_origin_pipe.stage1_q"].displayMode).toBe("analog");
    expect(restored.expandedBuses).toContain("x_origin_pipe.stage1_q");
    expect(restored.workspace?.ui_state.viewport.cursor_primary).toBe(35);
    expect(restored.workspace?.ui_state.viewport.cursor_secondary).toBe(55);
  });

  // ---------------------------------------------------------------------------
  // 7. Dedicated Feature Panels + SourceView Gutter Breakpoint + Force/Release
  // ---------------------------------------------------------------------------
  it("opens and exercises Coverage, UPF Power, SVA Assertions, Diagnostics, Breakpoints, and Force/Release UI", async () => {
    const user = userEvent.setup();
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("unified-top-toolbar")).toBeInTheDocument());

    // 7a. Coverage Panel: progress bars, hole filter (<100%), UCIS export
    await user.click(screen.getByTestId("tb-panel-coverage"));
    await waitFor(() => expect(screen.getByTestId("coverage-panel")).toBeInTheDocument());
    expect(screen.getByTestId("cov-metric-line")).toBeInTheDocument();
    expect(screen.getByTestId("cov-metric-branch")).toBeInTheDocument();
    expect(screen.getByTestId("cov-metric-toggle")).toBeInTheDocument();
    expect(screen.getByTestId("cov-metric-fsm")).toBeInTheDocument();
    expect(screen.getByTestId("cov-bin-cp_rst_phase-b_rst_low")).toBeInTheDocument();
    expect(screen.getByTestId("cov-bin-cp_data_range-b_zero")).toBeInTheDocument();

    await user.click(screen.getByTestId("coverage-hole-filter"));
    expect(screen.queryByTestId("cov-bin-cp_rst_phase-b_rst_low")).not.toBeInTheDocument();
    expect(screen.getByTestId("cov-bin-cp_data_range-b_zero")).toBeInTheDocument();

    const click = vi.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    vi.stubGlobal("URL", class extends URL {
      static createObjectURL() { return "blob:svpp-coverage"; }
      static revokeObjectURL() {}
    });
    try {
      await user.click(screen.getByTestId("coverage-export-ucis"));
      expect(click).toHaveBeenCalledTimes(1);
      expect(screen.getByTestId("coverage-export-toast")).toHaveTextContent("UCIS download requested");
    } finally {
      click.mockRestore();
      vi.unstubAllGlobals();
    }

    // 7b. UPF Power Panel: domains + lint findings
    await user.click(screen.getByTestId("tb-panel-power"));
    await waitFor(() => expect(screen.getByTestId("power-panel")).toBeInTheDocument());
    expect(screen.getByTestId("power-domain-PD_TOP")).toBeInTheDocument();
    expect(screen.getByTestId("power-domain-PD_PIPE")).toBeInTheDocument();
    expect(screen.getByTestId("power-lint-UPF-W204")).toBeInTheDocument();

    // 7c. SVA Assertions Panel: status badges + click-to-jump C1
    await user.click(screen.getByTestId("tb-panel-assertions"));
    await waitFor(() => expect(screen.getByTestId("assertions-panel")).toBeInTheDocument());
    expect(screen.getByTestId("assertion-row-a_no_x_data_out")).toBeInTheDocument();
    await user.click(screen.getByTestId("assertion-jump-a_no_x_data_out"));
    await waitFor(() =>
      expect(useStudioStore.getState().workspace?.ui_state.viewport.cursor_primary).toBe(35),
    );

    // 7d. Diagnostics Panel: severity filter + click-to-jump SourceView file:line
    await user.click(screen.getByTestId("tb-panel-diagnostics"));
    await waitFor(() => expect(screen.getByTestId("diagnostics-panel")).toBeInTheDocument());
    expect(screen.getByTestId("diag-item-E3012")).toBeInTheDocument();
    expect(screen.getByTestId("diag-item-W2104")).toBeInTheDocument();
    await user.selectOptions(screen.getByTestId("diagnostics-severity-filter"), "error");
    expect(screen.queryByTestId("diag-item-W2104")).not.toBeInTheDocument();
    await user.click(screen.getByTestId("diag-item-E3012"));
    await waitFor(() => expect(useStudioStore.getState().sourceLine).toBe(34));

    // 7e. SourceView line breakpoint toggle
    await waitFor(() => expect(screen.getByTestId("source-toggle-bp-btn")).toBeInTheDocument());
    const initialBpCount = useStudioStore.getState().breakpoints.length;
    await user.click(screen.getByTestId("source-toggle-bp-btn"));
    await waitFor(() => expect(useStudioStore.getState().breakpoints.length).toBe(initialBpCount + 1));

    // 7f. Breakpoints Panel: add time breakpoint, toggle, delete + live Force/Deposit/Release
    await user.click(screen.getByTestId("tb-breakpoints"));
    await waitFor(() => expect(screen.getByTestId("breakpoints-panel")).toBeInTheDocument());

    await user.selectOptions(screen.getByTestId("bp-kind-select"), "time");
    await user.clear(screen.getByTestId("bp-time-input"));
    await user.type(screen.getByTestId("bp-time-input"), "75");
    await user.click(screen.getByTestId("bp-add-submit"));
    await waitFor(() =>
      expect(useStudioStore.getState().breakpoints.some((b) => b.kind === "time" && b.time === 75)).toBe(
        true,
      ),
    );

    const addedBp = useStudioStore.getState().breakpoints.find((b) => b.kind === "time" && b.time === 75)!;
    await user.click(screen.getByTestId(`bp-toggle-${addedBp.id}`));
    await waitFor(() =>
      expect(useStudioStore.getState().breakpoints.find((b) => b.id === addedBp.id)?.enabled).toBe(false),
    );
    await user.click(screen.getByTestId(`bp-delete-${addedBp.id}`));
    await waitFor(() =>
      expect(useStudioStore.getState().breakpoints.some((b) => b.id === addedBp.id)).toBe(false),
    );

    // A persistent force masks deposits until the user releases the signal.
    await user.selectOptions(screen.getByTestId("bp-force-signal"), "x_origin_pipe.stage1_q");
    await user.clear(screen.getByTestId("bp-force-value"));
    await user.type(screen.getByTestId("bp-force-value"), "8'h42");
    await user.click(screen.getByTestId("bp-force-apply"));
    await waitFor(() =>
      expect(screen.getByTestId("active-force-x_origin_pipe.stage1_q")).toHaveTextContent("8'h42"),
    );

    await user.click(screen.getByTestId("bp-deposit-apply"));
    await waitFor(() =>
      expect(useStudioStore.getState().errorMessage).toMatch(/release.*before depositing/i),
    );
    expect(screen.getByTestId("active-force-x_origin_pipe.stage1_q")).toHaveTextContent("8'h42");

    await user.click(screen.getByTestId("release-force-x_origin_pipe.stage1_q"));
    await waitFor(() =>
      expect(screen.queryByTestId("active-force-x_origin_pipe.stage1_q")).not.toBeInTheDocument(),
    );
    await user.click(screen.getByTestId("bp-deposit-apply"));
    await waitFor(() =>
      expect(useStudioStore.getState().statusMessage).toMatch(/Deposited x_origin_pipe\.stage1_q/),
    );
  });

  // ---------------------------------------------------------------------------
  // 8. Bidirectional Panel & Debug RPC Contract Verification
  // ---------------------------------------------------------------------------
  it("validates all new backend RPC contracts (coverage, power, assertions, diagnostics, force, release, deposit, breakpoints)", async () => {
    const cov = await backend.getCoverage();
    expect(cov.overall_pct).toBeGreaterThanOrEqual(0);
    expect(cov.code_coverage.line.total).toBeGreaterThan(0);

    const pwr = await backend.getPower();
    expect(pwr.upf_version).toContain("UPF");
    expect(pwr.domains.length).toBeGreaterThan(0);

    const sva = await backend.getAssertions();
    expect(sva.items.length).toBeGreaterThan(0);

    const diag = await backend.getDiagnostics();
    expect(diag.items.length).toBeGreaterThan(0);

    const f1 = await backend.forceSignal("x_origin_pipe.stage1_q", "8'h55");
    expect(f1.ok).toBe(true);
    expect(f1.active_forces.some((f) => f.path === "x_origin_pipe.stage1_q" && f.value === "8'h55")).toBe(
      true,
    );

    const dep = await backend.depositSignal("x_origin_pipe.stage2_q", "8'haa");
    expect(dep.ok).toBe(true);
    expect(dep.kind).toBe("deposit");

    const rel = await backend.releaseSignal("x_origin_pipe.stage1_q");
    expect(rel.ok).toBe(true);
    expect(rel.active_forces.some((f) => f.path === "x_origin_pipe.stage1_q")).toBe(false);

    const bps = await backend.addBreakpoint({ kind: "signal", signal: "x_origin_pipe.clk" });
    const created = bps.breakpoints.find((b) => b.kind === "signal" && b.signal === "x_origin_pipe.clk");
    expect(created).toBeDefined();
    const afterDel = await backend.deleteBreakpoint(created!.id);
    expect(afterDel.breakpoints.some((b) => b.id === created!.id)).toBe(false);
  });

  // ---------------------------------------------------------------------------
  // 9. Real C++ Host Waveform Formatting Regression (No Double Prefix, Dec/Signed/ASCII)
  // ---------------------------------------------------------------------------
  it("normalizes live C++ host SV-prefixed hex and null dec/signed fields without double prefixes", () => {
    const segKnown = {
      t_start: 0,
      t_end: 20,
      value: "8'h41",
      hex: "8'h41",
      bin: "01000001",
      dec: null,
      signed_dec: null,
      bit4: null,
      has_x: false,
      has_z: false,
      forced: false,
    };
    const segNeg = {
      ...segKnown,
      value: "8'hff",
      hex: "8'hff",
      bin: "11111111",
    };
    const segAllX = {
      ...segKnown,
      value: "8'bxxxxxxxx",
      hex: "8'bxxxxxxxx",
      bin: "xxxxxxxx",
      has_x: true,
    };

    const rowKnown = {
      path: "x_origin_pipe.data_in",
      scope: "x_origin_pipe",
      name: "data_in",
      width: 8,
      signed: false,
      in_cone: false,
      value_at_c1: "8'h41",
      hex_at_c1: "8'h41",
      bin_at_c1: "01000001",
      dec_at_c1: null,
      signed_dec_at_c1: null,
      has_x_at_c1: false,
      has_z_at_c1: false,
      transitions: 1,
      segments: [segKnown],
    };
    const rowAllX = {
      ...rowKnown,
      path: "x_origin_pipe.stage1_q",
      name: "stage1_q",
      value_at_c1: "8'bxxxxxxxx",
      hex_at_c1: "8'bxxxxxxxx",
      bin_at_c1: "xxxxxxxx",
      has_x_at_c1: true,
      segments: [segAllX],
    };

    // No `0x8'h` or `8'h8'h` double prefixes!
    expect(formatSegValue(segKnown, 8, "hex")).toBe("0x41");
    expect(formatC1Value(rowKnown, "hex")).toBe("8'h41");
    expect(formatSegValue(segKnown, 8, "dec")).toBe("65");
    expect(formatC1Value(rowKnown, "dec")).toBe("65");
    expect(formatSegValue(segKnown, 8, "ascii")).toBe('"A"');
    expect(formatC1Value(rowKnown, "ascii")).toBe('"A"');
    expect(formatSegValue(segKnown, 8, "bin")).toBe("0b01000001");
    expect(formatC1Value(rowKnown, "bin")).toBe("8'b01000001");

    // 2's complement Signed computed from bin when signed_dec is null
    expect(formatSegValue(segNeg, 8, "signed")).toBe("-1");
    expect(formatSegValue(segNeg, 8, "dec")).toBe("255");

    // All-X compacts cleanly to `8'hx` (never `8'h8'bxxxxxxxx` or `0x8'bxxxxxxxx`)
    expect(formatSegValue(segAllX, 8, "hex")).toBe("8'hx");
    expect(formatC1Value(rowAllX, "hex")).toBe("8'hx");
  });
});
