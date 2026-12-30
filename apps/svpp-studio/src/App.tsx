import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { backend, isNativeInProcessBridge, isNativeMacOsRuntime, isTauriRuntime } from "./backend";
import {
  installStudioAutomationBus,
  registerPaneVisibilityForAutomation,
} from "./testing/studioAutomationBus";
import { extractBranchOutcomes } from "./contracts/evidenceContract";
import { AssertionsPanel } from "./components/AssertionsPanel";
import { BreakpointsPanel } from "./components/BreakpointsPanel";
import { CommandPalette, type PaletteCommand } from "./components/CommandPalette";
import { ConeSchematic } from "./components/ConeSchematic";
import { ContextBar } from "./components/ContextBar";
import { CoveragePanel } from "./components/CoveragePanel";
import { DebugStoryStrip } from "./components/DebugStoryStrip";
import { DesignTree } from "./components/DesignTree";
import { DiagnosticsPanel } from "./components/DiagnosticsPanel";
import { EvidenceConsole } from "./components/EvidenceConsole";
import {
  AssertionsIcon,
  BreakpointIcon,
  CommandIcon,
  ConeIcon,
  ConsoleRailIcon,
  CoverageIcon,
  DiagnosticsIcon,
  HelpIcon,
  PaneBottomIcon,
  PaneLeftIcon,
  PaneRightIcon,
  PowerIcon,
  SourceRailIcon,
  ThemeIcon,
  TreeRailIcon,
  UvmRailIcon,
  WaveRailIcon,
  WhatIfIcon,
  WideWaveLayoutIcon,
} from "./components/Icons";
import { MenuBar, type MenuDef } from "./components/MenuBar";
import { PowerPanel } from "./components/PowerPanel";
import { ProposalsCopilot } from "./components/ProposalsCopilot";
import { ShortcutSheet } from "./components/ShortcutSheet";
import { SourceView } from "./components/SourceView";
import { TraceView } from "./components/TraceView";
import {
  BottomStrip,
  type BottomTabId,
  type WorkbenchMessage,
} from "@silicon/workbench-kit";
import { UvmPanel } from "./components/UvmPanel";
import { WelcomePane } from "./components/WelcomePane";
import { WhatIfDrawer } from "./components/WhatIfDrawer";
import { WorkbenchDock, type DockSlots, type PaneVisibility } from "./components/WorkbenchDock";
import { isMcpAppSurface, mcpBridge } from "./mcpApp";
import {
  echoStudioTcl,
  syncStudioCursor,
  syncStudioSignalSelection,
  syncStudioSourceFocus,
  useStudioCrossProbe,
} from "./store/crossProbeBridge";
import { useStudioStore, type StudioStore } from "./store/studioStore";
import { getThemeById, STUDIO_THEMES } from "./themes";

function isTypingTarget(target: EventTarget | null): boolean {
  if (!(target instanceof HTMLElement)) return false;
  const tag = target.tagName;
  return tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || target.isContentEditable;
}

function findSignalDeclLine(sourceText: string, signalPath: string): number {
  const leaf = signalPath.split(".").pop()?.trim() ?? signalPath.trim();
  if (!leaf || !sourceText) return 1;
  const escaped = leaf.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const declRe = new RegExp(
    `\\b(?:input|output|inout|logic|wire|reg|bit|tri|int|integer|byte|shortint|longint|parameter|localparam)\\b[^;\\n]*\\b${escaped}\\b`,
  );
  const wordRe = new RegExp(`\\b${escaped}\\b`);
  const lines = sourceText.split("\n");
  for (let i = 0; i < lines.length; i++) {
    const code = lines[i].split("//")[0] ?? lines[i];
    if (declRe.test(code)) return i + 1;
  }
  for (let i = 0; i < lines.length; i++) {
    const code = lines[i].split("//")[0] ?? lines[i];
    if (wordRe.test(code)) return i + 1;
  }
  return 1;
}

/**
 * Root SV++ workbench shell.
 *
 * Coordinates menu commands, global keyboard shortcuts, Dockview pane visibility,
 * live host event subscriptions, and modal drawers (Command Palette, Shortcuts,
 * What-If / Force drawer, and Trace Diff modal).
 */
export function App() {
  const store = useStudioStore();
  const {
    workspace,
    waveform,
    sourcePath,
    sourceText,
    sourceLine,
    sourceOutline,
    lastCodeTrace,
    selectedSignal,
    radix,
    layoutPreset,
    focusMode,
    theme,
    showWelcome,
    paletteOpen,
    shortcutsOpen,
    diffModalOpen,
    whatIfOpen,
    whatIfInitialTab,
    whatIfTargetSignal,
    whatIfLoading,
    whatIfResult,
    traceGroups,
    traceSignalConfigs,
    expandedBuses,
    coverageReport,
    powerReport,
    assertionsReport,
    diagnosticsReport,
    activeForces,
    breakpoints,
    simBusy,
    aiLoading,
    aiProgressLabel,
    ollamaStatus,
    sseMode,
    copilotMessages,
    copilotThreads,
    activeThreadId,
    copilotSettings,
    copilotMetrics,
    statusMessage,
    errorMessage,
    activeDockPanel,
    showSvaOverlay,
    showUpfOverlay,
    showDiffOverlay,
    marchingMode,
    uvmReport,
  } = store;

  const sessionImportRef = useRef<HTMLInputElement>(null);
  const [importKind, setImportKind] = useState<"gtkw" | "session">("gtkw");

  const [diffRef, setDiffRef] = useState("");
  const [diffDut, setDiffDut] = useState("");
  const [diffClk, setDiffClk] = useState("");
  const [paneVisibility, setPaneVisibility] = useState<PaneVisibility>({
    left: true,
    bottom: true,
    right: false,
  });
  const inspectFailure = useCallback<StudioStore["inspectFailure"]>(async (selected) => {
    setPaneVisibility((v) => v.bottom ? v : { ...v, bottom: true });
    await useStudioStore.getState().inspectFailure(selected);
  }, []);
  const assertionFailCount = workspace?.assertions_failed ?? assertionsReport?.failed ?? 0;
  const paneVisibilityRef = useRef(paneVisibility);
  paneVisibilityRef.current = paneVisibility;

  useEffect(() => {
    registerPaneVisibilityForAutomation(() => paneVisibilityRef.current, setPaneVisibility);
    installStudioAutomationBus();
  }, []);

  useEffect(() => {
    setPaneVisibility({ left: true, bottom: true, right: false });
  }, [layoutPreset]);

  useEffect(() => {
    void store.init();
    let disposed = false;
    let unlisten: (() => void) | null = null;
    void backend
      .subscribeStudioEvents({
        onUiState: (nextState) => {
          void useStudioStore.getState().handleLiveUiState(nextState);
        },
        onLayoutLoaded: (rawJson) => {
          void useStudioStore.getState().loadSvppwLayout(rawJson);
        },
        onWaveDiagramPatch: (patch) => {
          void useStudioStore.getState().applyWaveDiagramPatch(patch);
        },
        onWcpSignalColor: (ev) => {
          useStudioStore.getState().handleWcpSignalColor(ev);
        },
        onOllamaStatus: (st) => {
          useStudioStore.getState().handleOllamaStatus(st);
        },
        onCopilotToolStart: (ev) => {
          useStudioStore.getState().handleCopilotToolStart(ev);
        },
        onCopilotToolDone: (ev) => {
          useStudioStore.getState().handleCopilotToolDone(ev);
        },
        onCopilotToken: (ev) => {
          useStudioStore.getState().handleCopilotToken(ev);
        },
        onCopilotDone: (job) => {
          void useStudioStore.getState().handleCopilotDone(job);
        },
        onCopilotError: (ev) => {
          useStudioStore.getState().handleCopilotError(ev);
        },
        onTransportChange: (mode) => {
          useStudioStore.getState().setSseMode(mode);
        },
      })
      .then((fn) => {
        if (disposed) {
          fn();
        } else {
          unlisten = fn;
        }
      })
      .catch(() => {
        // Subscription failures are surfaced via transport state; prevent unhandled rejection.
      });

    const unsubMcp = isMcpAppSurface
      ? mcpBridge.onToolResult(() => {
          void useStudioStore.getState().refreshAll();
        })
      : () => {};

    return () => {
      disposed = true;
      unlisten?.();
      unlisten = null;
      unsubMcp();
    };
  }, []);

  useEffect(() => {
    let focusRafId: number | null = null;
    const cancelFocusRaf = () => {
      if (focusRafId !== null) {
        cancelAnimationFrame(focusRafId);
        focusRafId = null;
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      const mod = e.metaKey || e.ctrlKey;
      const st = useStudioStore.getState();
      if (mod && e.key.toLowerCase() === "k") {
        e.preventDefault();
        st.setPaletteOpen(!st.paletteOpen);
        return;
      }
      if (mod && e.altKey && e.key.toLowerCase() === "b") {
        e.preventDefault();
        setPaneVisibility((v) => ({ ...v, right: !v.right }));
        return;
      }
      if (mod && !e.altKey && e.key.toLowerCase() === "b") {
        e.preventDefault();
        setPaneVisibility((v) => ({ ...v, left: !v.left }));
        return;
      }
      if (mod && e.key.toLowerCase() === "j") {
        e.preventDefault();
        setPaneVisibility((v) => ({ ...v, bottom: !v.bottom }));
        return;
      }
      if (mod && e.key.toLowerCase() === "o") {
        e.preventDefault();
        if (e.shiftKey) void st.pickAndLoadFolder();
        else void st.pickAndLoadFile();
        return;
      }
      if (mod && e.key.toLowerCase() === "s") {
        e.preventDefault();
        st.saveSvppwLayout();
        return;
      }
      if (mod && e.shiftKey && e.key.toLowerCase() === "r") {
        e.preventDefault();
        void st.reloadWorkspace();
        return;
      }
      // Direct pane focus shortcuts: ⌘1 svTree, ⌘2 svWave, ⌘3 svSource, ⌘4 svCone, ⌘5 svAgent
      if (e.altKey && !mod && !e.shiftKey && /^[1-4]$/.test(e.key)) {
        e.preventDefault();
        const modes = ["debug", "uvm", "signoff", "whatif"] as const;
        st.setFocusMode(modes[Number(e.key) - 1]);
        return;
      }
      if (mod && !e.shiftKey && !e.altKey && /^[1-5]$/.test(e.key)) {
        e.preventDefault();
        const paneIdx = Number(e.key);
        const focusEl = (getEl: () => HTMLElement | null) => {
          cancelFocusRaf();
          const el = getEl();
          if (el) {
            el.focus();
          } else {
            focusRafId = requestAnimationFrame(() => {
              focusRafId = null;
              getEl()?.focus();
            });
          }
        };
        if (paneIdx === 1) {
          setPaneVisibility((v) => ({ ...v, left: true }));
          focusEl(
            () =>
              document.querySelector<HTMLElement>('[data-testid="design-hierarchy-tree"]') ??
              document.querySelector<HTMLElement>('[data-testid="design-signals-table"] .signals-table-body'),
          );
        } else if (paneIdx === 2) {
          focusEl(
            () =>
              document.querySelector<HTMLElement>('[data-testid="trace-view"]') ??
              document.querySelector<HTMLElement>('[data-testid="trace-grid"]'),
          );
        } else if (paneIdx === 3) {
          setPaneVisibility((v) => ({ ...v, bottom: true }));
          st.openDockPanel("source");
          focusEl(() => document.querySelector<HTMLElement>('[data-testid="source-view"]'));
        } else if (paneIdx === 4) {
          setPaneVisibility((v) => ({ ...v, bottom: true }));
          st.openDockPanel("cone");
          focusEl(() => document.querySelector<HTMLElement>('[data-testid="cone-schematic"]'));
        } else if (paneIdx === 5) {
          setPaneVisibility((v) => ({ ...v, right: true }));
          focusEl(() =>
            document.querySelector<HTMLElement>('[data-testid="proposals-copilot"] textarea'),
          );
        }
        return;
      }
      if (isTypingTarget(e.target)) return;

      const lower = e.key.toLowerCase();
      if (e.key === "?") {
        e.preventDefault();
        st.setShortcutsOpen(!st.shortcutsOpen);
      } else if (e.key === "+" || e.key === "=") {
        e.preventDefault();
        void st.zoomBy(0.65);
      } else if (e.key === "-") {
        e.preventDefault();
        void st.zoomBy(1.5);
      } else if (lower === "f") {
        e.preventDefault();
        void st.fitAll();
      } else if (lower === "r" && !mod) {
        if (st.workspace?.sim_control.available && !st.simBusy) {
          e.preventDefault();
          void st.simControl("reset");
        }
      } else if (e.key === "F7") {
        if (st.workspace?.sim_control.available && !st.simBusy && !st.workspace.sim_control.finished) {
          e.preventDefault();
          void st.simControl("step_delta");
        }
      } else if (e.key === "F8") {
        if (st.workspace?.sim_control.available && !st.simBusy && !st.workspace.sim_control.finished) {
          e.preventDefault();
          void st.simControl("step_time");
        }
      } else if (e.key === "F5") {
        if (st.workspace?.sim_control.available && !st.simBusy && !st.workspace.sim_control.finished) {
          e.preventDefault();
          if (e.shiftKey) void st.simControl("run_to_end");
          else void st.simControl("run_ticks", 50);
        }
      } else if (e.key === "F6" && e.shiftKey) {
        if (st.workspace?.sim_control.available) {
          e.preventDefault();
          void st.simControl("stop");
        }
      } else if (lower === "w" && !mod) {
        if (st.workspace?.sim_control.available) {
          e.preventDefault();
          st.openWhatIf(st.selectedSignal, "whatif");
        }
      } else if (lower === "d" && !mod) {
        e.preventDefault();
        st.setDiffModalOpen(true);
      } else if (lower === "b" && !mod) {
        e.preventDefault();
        st.openDockPanel("breakpoints");
      } else if (lower === "t" && !mod) {
        e.preventDefault();
        st.toggleTheme();
      } else if (lower === "c" && !mod && st.selectedSignal) {
        e.preventDefault();
        void st.runCone(st.selectedSignal);
      } else if (lower === "x" && !mod && st.selectedSignal) {
        e.preventDefault();
        void st.runXOrigin(st.selectedSignal);
      }
    };
    window.addEventListener("keydown", onKeyDown);
    return () => {
      cancelFocusRaf();
      window.removeEventListener("keydown", onKeyDown);
    };
  }, []);

  const allSignals = useMemo(
    () => (workspace?.scopes ?? []).flatMap((sc) => sc.signals),
    [workspace],
  );

  const menus: MenuDef[] = useMemo(
    () => [
      {
        label: "File",
        items: [
          { label: "Open File (.sv / .vcd / .fst)…", keys: "⌘O", onClick: () => void store.pickAndLoadFile() },
          { label: "Open Folder…", keys: "⇧⌘O", onClick: () => void store.pickAndLoadFolder() },
          { label: "Attach RTL Folder to Waveform…", onClick: () => void store.attachSources(undefined, "folder") },
          { label: "Attach Filelist (.f) / Source File…", onClick: () => void store.attachSources(undefined, "file") },
          { label: "Hot Reload Design (Preserve Signals)", keys: "⇧⌘R", onClick: () => void store.reloadWorkspace() },
          { sep: true },
          { label: "Save svWave Layout (.svppw)…", keys: "⌘S", onClick: () => store.saveSvppwLayout() },
          {
            label: "Import Trace Layout (.gtkw)…",
            onClick: () => {
              setImportKind("gtkw");
              sessionImportRef.current?.click();
            },
          },
          { label: "Export Trace Layout (.gtkw)", onClick: () => store.exportGtkw() },
          {
            label: "Import Session (.svpp-session)…",
            onClick: () => {
              setImportKind("session");
              sessionImportRef.current?.click();
            },
          },
          { label: "Export Session (.svpp-session)", onClick: () => store.exportSession() },
          { sep: true },
          { label: "Compare Traces (diff_traces)…", keys: "D", onClick: () => store.setDiffModalOpen(true) },
          { sep: true },
          { label: "Launchpad / Welcome", checked: showWelcome, onClick: () => store.setShowWelcome(!showWelcome) },
          { label: "Refresh Workspace", onClick: () => void store.refreshAll() },
        ],
      },
      {
        label: "View",
        items: [
          { label: "Focus Mode: Debug Wave", keys: "⌥1", checked: focusMode === "debug", onClick: () => store.setFocusMode("debug") },
          { label: "Focus Mode: UVM & RAL", keys: "⌥2", checked: focusMode === "uvm", onClick: () => store.setFocusMode("uvm") },
          { label: "Focus Mode: Signoff (Cov / SVA / UPF)", keys: "⌥3", checked: focusMode === "signoff", onClick: () => store.setFocusMode("signoff") },
          { label: "Focus Mode: What-If & Replay", keys: "⌥4", checked: focusMode === "whatif", onClick: () => store.setFocusMode("whatif") },
          { sep: true },
          { label: "Layout: Debug", checked: layoutPreset === "debug", onClick: () => store.setLayoutPreset("debug") },
          { label: "Layout: Wide svWave", checked: layoutPreset === "wide-wave", onClick: () => store.setLayoutPreset("wide-wave") },
          { label: "Layout: Wave + Source", checked: layoutPreset === "wave-source", onClick: () => store.setLayoutPreset("wave-source") },
          { label: "Layout: Full (6 Panes)", checked: layoutPreset === "full", onClick: () => store.setLayoutPreset("full") },
          { sep: true },
          {
            label: "Show svTree Sidebar",
            keys: "⌘B",
            checked: paneVisibility.left,
            onClick: () => setPaneVisibility((v) => ({ ...v, left: !v.left })),
          },
          {
            label: "Show Bottom Panel (svSource & svCone)",
            keys: "⌘J",
            checked: paneVisibility.bottom,
            onClick: () => setPaneVisibility((v) => ({ ...v, bottom: !v.bottom })),
          },
          {
            label: "Show svAgent Pane",
            keys: "⌥⌘B",
            checked: paneVisibility.right,
            onClick: () => setPaneVisibility((v) => ({ ...v, right: !v.right })),
          },
          { sep: true },
          { label: "Panel: svCov (Coverage & UCIS)", checked: activeDockPanel === "coverage", onClick: () => store.openDockPanel("coverage") },
          { label: "Panel: svPower (UPF 3.1 Power)", checked: activeDockPanel === "power", onClick: () => store.openDockPanel("power") },
          { label: "Panel: svAssert (SVA Assertions)", checked: activeDockPanel === "assertions", onClick: () => store.openDockPanel("assertions") },
          { label: "Panel: svDiag (Diagnostics)", checked: activeDockPanel === "diagnostics", onClick: () => store.openDockPanel("diagnostics") },
          { label: "Panel: svDebug (Breakpoints & Forces)", keys: "B", checked: activeDockPanel === "breakpoints", onClick: () => store.openDockPanel("breakpoints") },
          { label: "Panel: svUVM (UVM & RAL)", checked: activeDockPanel === "uvm", onClick: () => store.openDockPanel("uvm") },
          { sep: true },
          { label: "Overlay: SVA Assertion Markers", checked: showSvaOverlay, onClick: () => store.setShowSvaOverlay(!showSvaOverlay) },
          { label: "Overlay: UPF 3.1 Power Bands", checked: showUpfOverlay, onClick: () => store.setShowUpfOverlay(!showUpfOverlay) },
          { label: "Overlay: svDiff Mismatch Spans", checked: showDiffOverlay, onClick: () => store.setShowDiffOverlay(!showDiffOverlay) },
          { label: "Waveform: Marching Mode", checked: marchingMode, onClick: () => store.setMarchingMode(!marchingMode) },
          { sep: true },
          { label: "Zoom In", keys: "+", onClick: () => void store.zoomBy(0.65) },
          { label: "Zoom Out", keys: "-", onClick: () => void store.zoomBy(1.5) },
          { label: "Fit Full Trace", keys: "F", onClick: () => void store.fitAll() },
          { sep: true },
          ...STUDIO_THEMES.map((t) => ({
            label: `Theme: ${t.label}`,
            checked: theme === t.id,
            onClick: () => store.setTheme(t.id),
          })),
        ],
      },
      {
        label: "Evidence",
        items: [
          { label: "Inspect Full Scope @ C1", onClick: () => void store.runInspectAll() },
          {
            label: "Trace Driver Cone (Selected)",
            keys: "C",
            disabled: !selectedSignal,
            onClick: () => selectedSignal && void store.runCone(selectedSignal),
          },
          {
            label: "Trace Active Loads (Selected)",
            keys: "L",
            disabled: !selectedSignal,
            onClick: () => selectedSignal && void store.runTraceLoads(selectedSignal),
          },
          {
            label: "Find X-Origin (Selected)",
            keys: "X",
            disabled: !selectedSignal,
            onClick: () => selectedSignal && void store.runXOrigin(selectedSignal),
          },
          {
            label: "What-If Counterfactual Force Probe…",
            keys: "W",
            disabled: !workspace?.sim_control.available,
            onClick: () => store.openWhatIf(selectedSignal, "whatif"),
          },
          {
            label: "Force / Release / Deposit Signal…",
            disabled: !workspace?.sim_control.available,
            onClick: () => store.openWhatIf(selectedSignal, "force"),
          },
          {
            label: "Rewind Simulation to C1",
            disabled: !workspace?.sim_control.available,
            onClick: () => {
              const t = workspace?.ui_state.viewport.cursor_primary ?? 0;
              void store.rewindToTime(t);
            },
          },
          { sep: true },
          { label: "Diagnose @ C1 with Ollama", onClick: () => void store.diagnoseOllama() },
        ],
      },
      {
        label: "Help",
        items: [
          { label: "Command Palette", keys: "⌘K", onClick: () => store.setPaletteOpen(true) },
          { label: "Keyboard & Workflow Guide", keys: "?", onClick: () => store.setShortcutsOpen(true) },
          { sep: true },
          {
            label: "Demo: X-Origin Pipeline Bug",
            hint: "demo/x_origin_pipe.sv",
            checked: workspace?.demo_key === "x-origin",
            onClick: () => void store.loadDemo("x-origin"),
          },
          {
            label: "Demo: 8-bit Sync Counter",
            hint: "demo/counter_top.sv",
            checked: workspace?.demo_key === "counter",
            onClick: () => void store.loadDemo("counter"),
          },
          {
            label: "Demo: Tri-State Bus Contention",
            hint: "demo/tristate_top.sv",
            checked: workspace?.demo_key === "tristate",
            onClick: () => void store.loadDemo("tristate"),
          },
        ],
      },
    ],
    [
      workspace,
      layoutPreset,
      focusMode,
      theme,
      showWelcome,
      selectedSignal,
      activeDockPanel,
      paneVisibility,
      showSvaOverlay,
      showUpfOverlay,
      showDiffOverlay,
      marchingMode,
    ],
  );

  const paletteCommands: PaletteCommand[] = useMemo(
    () => [
      { id: "demo-x", group: "Demo", label: "Load X-Origin Pipeline Bug", detail: "demo/x_origin_pipe.sv", run: () => void store.loadDemo("x-origin") },
      { id: "demo-c", group: "Demo", label: "Load 4-bit Sync Counter", detail: "demo/sync_counter.sv", run: () => void store.loadDemo("counter") },
      { id: "demo-t", group: "Demo", label: "Load Tri-State Bus", detail: "demo/tristate_bus.sv", run: () => void store.loadDemo("tristate") },
      { id: "file-open", group: "File", label: "Open .sv / .vcd / .fst File…", shortcut: "⌘O", run: () => void store.pickAndLoadFile() },
      { id: "folder-open", group: "File", label: "Open Folder…", shortcut: "⇧⌘O", run: () => void store.pickAndLoadFolder() },
      { id: "file-attach-rtl", group: "File", label: "Attach RTL Folder to Loaded Waveform…", run: () => void store.attachSources(undefined, "folder") },
      { id: "file-attach-flist", group: "File", label: "Attach Filelist (.f) / Source File to Waveform…", run: () => void store.attachSources(undefined, "file") },
      { id: "file-reload", group: "File", label: "Hot Reload Design (Preserve Signals & Cursors)", shortcut: "⇧⌘R", run: () => void store.reloadWorkspace() },
      { id: "layout-save", group: "svWave", label: "Save svWave Layout (.svppw)", shortcut: "⌘S", run: () => store.saveSvppwLayout() },
      { id: "gtkw-export", group: "svWave", label: "Export Trace Layout (.gtkw)", run: () => store.exportGtkw() },
      { id: "session-export", group: "File", label: "Export Canonical Debug Session (.svpp-session)", run: () => store.exportSession() },
      { id: "overlay-sva", group: "svWave", label: "Toggle SVA Assertion Track Markers", run: () => store.setShowSvaOverlay(!useStudioStore.getState().showSvaOverlay) },
      { id: "overlay-upf", group: "svWave", label: "Toggle UPF 3.1 Power-Domain Shading Bands", run: () => store.setShowUpfOverlay(!useStudioStore.getState().showUpfOverlay) },
      { id: "overlay-diff", group: "svWave", label: "Toggle svDiff Mismatch Spans", run: () => store.setShowDiffOverlay(!useStudioStore.getState().showDiffOverlay) },
      { id: "wave-marching", group: "svWave", label: "Toggle Waveform Marching Mode", run: () => store.setMarchingMode(!useStudioStore.getState().marchingMode) },
      {
        id: "sim-rewind",
        group: "Sim",
        label: "Rewind Simulation to Cursor C1 (Reverse Debug)",
        run: () => {
          const t = useStudioStore.getState().workspace?.ui_state.viewport.cursor_primary ?? 0;
          void store.rewindToTime(t);
        },
      },
      { id: "panel-uvm", group: "Panel", label: "Open svUVM (Topology, Objections & RAL)", run: () => store.openDockPanel("uvm") },
      {
        id: "trace-loads",
        group: "Evidence",
        label: "Trace Active Downstream Loads (Fan-Out @ C1)",
        shortcut: "L",
        run: () => selectedSignal && void store.runTraceLoads(selectedSignal),
      },
      { id: "diff-open", group: "Evidence", label: "Run svDiff Trace Comparison", detail: "Seam 5 diff_traces", shortcut: "D", run: () => store.setDiffModalOpen(true) },
      { id: "whatif-open", group: "Sim", label: "Open What-If Counterfactual Force Probe", detail: "Zero side-effect snapshot + rollback", shortcut: "W", run: () => store.openWhatIf(selectedSignal, "whatif") },
      { id: "force-open", group: "Sim", label: "Force / Release / Deposit Signal", detail: "Live simulator override", run: () => store.openWhatIf(selectedSignal, "force") },
      { id: "panel-cov", group: "Panel", label: "Open svCov (Coverage & UCIS)", run: () => store.openDockPanel("coverage") },
      { id: "panel-pwr", group: "Panel", label: "Open svPower (UPF 3.1 Power Domains)", run: () => store.openDockPanel("power") },
      { id: "inspect-failure", group: "Evidence", label: "Inspect first failure", detail: "svAssert · svWave · svSource", run: () => void inspectFailure() },
      { id: "panel-sva", group: "Panel", label: "Open svAssert (SVA Assertions & Cover)", run: () => store.openDockPanel("assertions") },
      { id: "panel-diag", group: "Panel", label: "Open svDiag (Compiler Diagnostics)", run: () => store.openDockPanel("diagnostics") },
      { id: "panel-bp", group: "Panel", label: "Open svDebug (Breakpoints & Forces)", shortcut: "B", run: () => store.openDockPanel("breakpoints") },
      { id: "sim-reset", group: "Sim", label: "Simulation: Reset to t=0", shortcut: "R", run: () => void store.simControl("reset") },
      { id: "sim-step-delta", group: "Sim", label: "Simulation: Step Δ Cycle", shortcut: "F7", run: () => void store.simControl("step_delta") },
      { id: "sim-step-time", group: "Sim", label: "Simulation: Step Time", shortcut: "F8", run: () => void store.simControl("step_time") },
      { id: "sim-run-50", group: "Sim", label: "Simulation: Run +50t", shortcut: "F5", run: () => void store.simControl("run_ticks", 50) },
      { id: "sim-run-end", group: "Sim", label: "Simulation: Run to End", shortcut: "⇧F5", run: () => void store.simControl("run_to_end") },
      { id: "sim-stop", group: "Sim", label: "Simulation: Stop / Pause", shortcut: "⇧F6", run: () => void store.simControl("stop") },
      { id: "inspect-all", group: "Evidence", label: "Inspect Full Scope @ C1", detail: "Seam 1 inspect_state", run: () => void store.runInspectAll() },
      { id: "ollama-diag", group: "Copilot", label: "Diagnose @ C1 with Ollama", detail: workspace?.ollama_url, run: () => void store.diagnoseOllama() },
      { id: "focus-debug", group: "Focus Mode", label: "Focus Mode: Debug Wave", detail: "svTree · svWave · svSource · svCone", shortcut: "⌥1", run: () => store.setFocusMode("debug") },
      { id: "focus-uvm", group: "Focus Mode", label: "Focus Mode: UVM & RAL", detail: "svTree · svUVM · svSource · svConsole", shortcut: "⌥2", run: () => store.setFocusMode("uvm") },
      { id: "focus-signoff", group: "Focus Mode", label: "Focus Mode: Signoff", detail: "svCov · svAssert · svPower · svDiag", shortcut: "⌥3", run: () => store.setFocusMode("signoff") },
      { id: "focus-whatif", group: "Focus Mode", label: "Focus Mode: What-If & Replay", detail: "svWave · svDebug · svCone · What-If", shortcut: "⌥4", run: () => store.setFocusMode("whatif") },
      { id: "layout-debug", group: "Layout", label: "Preset: Debug", run: () => store.setLayoutPreset("debug") },
      { id: "layout-wide-wave", group: "Layout", label: "Preset: Wide svWave", run: () => store.setLayoutPreset("wide-wave") },
      { id: "layout-ws", group: "Layout", label: "Preset: Wave + Source", run: () => store.setLayoutPreset("wave-source") },
      { id: "layout-full", group: "Layout", label: "Preset: Full (6 Panes)", run: () => store.setLayoutPreset("full") },
      {
        id: "pane-left",
        group: "Layout",
        label: "Toggle svTree Sidebar",
        shortcut: "⌘B",
        run: () => setPaneVisibility((v) => ({ ...v, left: !v.left })),
      },
      {
        id: "pane-bottom",
        group: "Layout",
        label: "Toggle Bottom Panel (svSource & svCone)",
        shortcut: "⌘J",
        run: () => setPaneVisibility((v) => ({ ...v, bottom: !v.bottom })),
      },
      {
        id: "pane-right",
        group: "Layout",
        label: "Toggle svAgent Pane",
        shortcut: "⌥⌘B",
        run: () => setPaneVisibility((v) => ({ ...v, right: !v.right })),
      },
      { id: "zoom-in", group: "Wave", label: "Zoom In", shortcut: "+", run: () => void store.zoomBy(0.65) },
      { id: "zoom-out", group: "Wave", label: "Zoom Out", shortcut: "-", run: () => void store.zoomBy(1.5) },
      { id: "zoom-fit", group: "Wave", label: "Fit All Waveforms", shortcut: "F", run: () => void store.fitAll() },
      ...STUDIO_THEMES.map((t) => ({
        id: `theme-${t.id}`,
        group: "Theme",
        label: `Theme: ${t.label}`,
        run: () => store.setTheme(t.id),
      })),
      {
        id: "toggle-fullscreen",
        group: "View",
        label: "Toggle Full Screen",
        shortcut: "⌃⌘F",
        run: () => {
          const w = window as unknown as {
            webkit?: { messageHandlers?: { svppWindow?: { postMessage: (msg: unknown) => void } } };
          };
          if (w.webkit?.messageHandlers?.svppWindow) {
            w.webkit.messageHandlers.svppWindow.postMessage({ action: "toggleFullScreen" });
          } else if (document.fullscreenElement) {
            void document.exitFullscreen?.();
          } else {
            void document.documentElement.requestFullscreen?.();
          }
        },
      },
      { id: "welcome", group: "View", label: "Toggle Welcome Launchpad", run: () => store.setShowWelcome(!showWelcome) },
      { id: "shortcuts", group: "Help", label: "Open Keyboard & Workflow Guide", shortcut: "?", run: () => store.setShortcutsOpen(true) },
      ...allSignals.slice(0, 24).map((sig) => ({
        id: `sig-x-${sig.path}`,
        group: "Signal",
        label: `Trace X-Origin: ${sig.name}`,
        detail: `${sig.path} (${sig.value_at_c1})`,
        run: () => void store.runXOrigin(sig.path),
      })),
    ],
    [workspace, theme, showWelcome, allSignals, selectedSignal],
  );

  const slots: DockSlots = useMemo(
    () => ({
      tree: (
        <DesignTree
          scopes={workspace?.scopes ?? []}
          selectedSignal={selectedSignal}
          c1={workspace?.ui_state.viewport.cursor_primary ?? null}
          simAvailable={workspace?.sim_control.available ?? false}
          onSelectSignal={(p) => store.selectSignal(p)}
          onToggleWatch={(p) => void store.toggleWatchSignal(p)}
          onAddSignals={(paths) => void store.addSignalsToWaveform(paths)}
          onRunCone={(p) => void store.runCone(p)}
          onRunXOrigin={(p) => void store.runXOrigin(p)}
          onWhyValue={(p) => {
            const sig = allSignals.find((s) => s.path === p);
            if (sig?.has_x) {
              void store.runXOrigin(p);
            } else {
              void store.runCone(p);
            }
            useStudioStore.setState({
              statusMessage: `Explaining value of ${p} @ C1=${workspace?.ui_state.viewport.cursor_primary ?? "end"}`,
            });
          }}
          onOpenWhatIf={(p) => store.openWhatIf(p, "whatif")}
          onOpenForce={(p) => store.openWhatIf(p, "force")}
          onGoToSource={(p) => {
            const targetFile = sourcePath ?? workspace?.source_files[0] ?? null;
            if (!targetFile) return;
            const line = findSignalDeclLine(sourceText, p);
            store.openDockPanel("source");
            void store.focusSource(targetFile, line);
            useStudioStore.setState({
              statusMessage: `Jumped to ${p} declaration at ${targetFile}:${line}`,
            });
          }}
          onCopyPath={(p) => {
            useStudioStore.setState({ statusMessage: `Copied ${p}` });
          }}
        />
      ),
      trace: (
        <TraceView
          waveform={waveform}
          annotations={workspace?.ui_state.annotations ?? []}
          radix={radix}
          theme={theme}
          selectedSignal={selectedSignal}
          traceGroups={traceGroups}
          traceSignalConfigs={traceSignalConfigs}
          expandedBuses={expandedBuses}
          onSelectSignal={(p) => store.selectSignal(p)}
          onFocusTime={(s, e, c1, c2) => void store.focusTime(s, e, c1, c2)}
          onZoomBy={(f, a) => void store.zoomBy(f, a)}
          onReorderSignal={(p, d) => void store.reorderWatchedSignal(p, d)}
          onMoveSignalTo={(from, to) => void store.moveWatchedSignalTo(from, to)}
          onAddSignals={(paths) => void store.addSignalsToWaveform(paths)}
          onRemoveSignal={(p) => void store.removeWatchedSignal(p)}
          onRunCone={(p) => void store.runCone(p)}
          onRunXOrigin={(p) => void store.runXOrigin(p)}
          onOpenForce={(p) => store.openWhatIf(p, "force")}
          onSetSignalConfig={(p, cfg) => store.setSignalConfig(p, cfg)}
          onToggleExpandBus={(p) => store.toggleExpandBus(p)}
          onCreateGroup={(nm, initSig, parentId) => store.createTraceGroup(nm, initSig, parentId)}
          onRenameGroup={(id, nm) => store.renameTraceGroup(id, nm)}
          onToggleGroup={(id) => store.toggleTraceGroup(id)}
          onDeleteGroup={(id) => store.deleteTraceGroup(id)}
          onAssignSignalGroup={(p, gid) => store.assignSignalToGroup(p, gid)}
        />
      ),
      source: (
        <SourceView
          file={sourcePath}
          text={sourceText}
          focusLine={sourceLine}
          sourceFiles={workspace?.source_files ?? []}
          sourceOutline={sourceOutline}
          codeTrace={lastCodeTrace}
          causalSignals={workspace?.ui_state.highlighted_cone ?? []}
          branchOutcomes={extractBranchOutcomes(workspace?.last_evidence ?? null)}
          liveSignals={allSignals}
          breakpoints={breakpoints}
          c1={workspace?.ui_state.viewport.cursor_primary ?? null}
          theme={theme}
          onSelectFile={(f) => void store.focusSource(f, 1)}
          onJumpBranch={(f, ln) => void store.focusSource(f, ln)}
          onToggleLineBreakpoint={(f, ln) => void store.toggleLineBreakpoint(f, ln)}
          onAddSignalToWave={(p) => void store.addSignalsToWaveform([p])}
          onAttachSources={(kind) => void store.attachSources(undefined, kind)}
          onTraceCodeSymbol={(action, symbol, f, ln) =>
            void store.traceCodeSymbol(action, symbol, f, ln)
          }
          onTraceXOrigin={(sig) => void store.runXOrigin(sig)}
          onClearCodeTrace={() => store.clearCodeTrace()}
        />
      ),
      schematic: (
        <ConeSchematic
          evidence={workspace?.last_evidence ?? null}
          onFocusNode={(sig, time, loc) => {
            store.selectSignal(sig);
            const vp = workspace?.ui_state.viewport;
            if (vp) {
              void store.focusTime(vp.t_start, vp.t_end, time, vp.cursor_secondary);
            }
            if (loc) {
              const idx = loc.lastIndexOf(":");
              if (idx > 0) {
                const f = loc.slice(0, idx);
                const ln = Number(loc.slice(idx + 1));
                if (Number.isFinite(ln) && ln > 0) {
                  void store.focusSource(f, ln);
                }
              }
            }
          }}
        />
      ),
      proposals: (
        <ProposalsCopilot
          decisions={workspace?.ui_state.decisions ?? []}
          mcpDecisionIds={workspace?.mcp_decision_ids ?? []}
          mcpBridgeEnabled={workspace?.mcp_bridge.enabled ?? false}
          messages={copilotMessages}
          ollamaUrl={workspace?.ollama_url ?? "http://localhost:11434"}
          ollamaStatus={ollamaStatus}
          aiLoading={aiLoading}
          aiProgressLabel={aiProgressLabel}
          c1={workspace?.ui_state.viewport.cursor_primary ?? null}
          c2={workspace?.ui_state.viewport.cursor_secondary ?? null}
          selectedSignal={selectedSignal}
          knownSignals={allSignals.map((s) => s.path)}
          sourceFiles={workspace?.source_files ?? []}
          threads={copilotThreads}
          activeThreadId={activeThreadId}
          settings={copilotSettings}
          metrics={copilotMetrics}
          onResolveDecision={(id, opt, note) => void store.resolveDecision(id, opt, note)}
          onDismissDecision={(id) => void store.dismissDecision(id)}
          onAskOllama={(q, m) => void store.askOllama(q, m)}
          onDiagnoseOllama={() => void store.diagnoseOllama()}
          onCancelOllama={() => void store.cancelOllama()}
          onRefreshOllamaStatus={() => void store.checkOllamaStatus(true)}
          onSelectModel={(m) => void store.setOllamaModel(m)}
          onModeChange={(mode) => void store.setCopilotMode(mode)}
          onUpdateSettings={(partial) => void store.updateCopilotSettings(partial)}
          onNewThread={() => void store.newCopilotThread()}
          onSwitchThread={(id) => void store.switchCopilotThread(id)}
          onClearThread={() => void store.clearCopilotThread()}
          onCompactThread={() => void store.compactCopilotThread()}
          onJumpSource={(f, ln) => void store.focusSource(f, ln)}
          onJumpSignalTime={(sig, t) => void store.jumpToSignalTime(sig, t)}
          onOpenCone={(sig) => void store.runCone(sig)}
          onOpenWhatIf={(sig) => store.openWhatIf(sig, "whatif")}
          onVerifyPatch={(p, code, msgId) => void store.verifyRtlPatch(p, code, msgId)}
        />
      ),
      evidence: (
        <EvidenceConsole
          evidence={workspace?.last_evidence ?? null}
          consoleEntries={workspace?.console ?? []}
          simStdout={workspace?.sim_stdout ?? ""}
          onRunDiff={(refP, dutP, clk) => void store.runDiff(refP, dutP, clk)}
          onJumpTime={(t) => {
            const vp = workspace?.ui_state.viewport;
            if (vp) void store.focusTime(vp.t_start, vp.t_end, t, vp.cursor_secondary);
          }}
        />
      ),
      coverage: (
        <CoveragePanel
          key={store.runGeneration}
          report={coverageReport}
          knownSignals={allSignals.map((s) => s.path)}
          onRefresh={() => void store.refreshCoverage()}
          onExportUcis={isTauriRuntime() ? () => backend.exportUcis() : undefined}
          onAddSignalsToWave={(paths) => {
            void store.addSignalsToWaveform(paths);
            store.openDockPanel("waveform");
          }}
        />
      ),
      power: (
        <PowerPanel
          report={powerReport}
          onRefresh={() => void store.refreshPower()}
          onJumpSource={(f, ln) => {
            store.openDockPanel("source");
            void store.focusSource(f, ln);
          }}
        />
      ),
      assertions: (
        <AssertionsPanel
          report={assertionsReport}
          onRefresh={() => void store.refreshAssertions()}
          onInspect={inspectFailure}
          onJumpTime={(t, lbl) => {
            const vp = workspace?.ui_state.viewport;
            const endMax = Math.max(20, workspace?.end_time ?? 100);
            const span = vp ? Math.max(20, vp.t_end - vp.t_start) : endMax;
            const ns = Math.max(0, t - Math.floor(span / 4));
            const ne = Math.min(endMax, Math.max(ns + 20, ns + span));
            void store.focusTime(ns, ne, t, vp?.cursor_secondary ?? null);
            store.openDockPanel("waveform");
            useStudioStore.setState({ statusMessage: `Jumped C1 to ${lbl} @ t=${t}` });
          }}
          onJumpSource={(f, ln) => {
            if (!useStudioStore.getState().workspace?.source_files.includes(f)) {
              useStudioStore.setState({ statusMessage: `Source unavailable · ${f}` });
              return;
            }
            store.openDockPanel("source");
            void store.focusSource(f, ln);
          }}
        />
      ),
      diagnostics: (
        <DiagnosticsPanel
          report={diagnosticsReport}
          onRefresh={() => void store.refreshDiagnostics()}
          onJumpSource={(f, ln) => {
            store.openDockPanel("source");
            void store.focusSource(f, ln);
          }}
        />
      ),
      breakpoints: (
        <BreakpointsPanel
          simAvailable={workspace?.sim_control.available ?? false}
          breakpoints={breakpoints}
          activeForces={activeForces}
          sourceFiles={workspace?.source_files ?? []}
          signals={allSignals}
          onAddBreakpoint={(bp) => void store.addBreakpoint(bp)}
          onToggleBreakpoint={(id) => void store.toggleBreakpoint(id)}
          onDeleteBreakpoint={(id) => void store.deleteBreakpoint(id)}
          onJumpSource={(f, ln) => {
            store.openDockPanel("source");
            void store.focusSource(f, ln);
          }}
          onForceSignal={(p, v) => void store.forceSignal(p, v)}
          onDepositSignal={(p, v) => void store.depositSignal(p, v)}
          onReleaseSignal={(p) => void store.releaseSignal(p)}
        />
      ),
      uvm: (
        <UvmPanel
          report={uvmReport}
          onRefresh={() => void store.refreshUvm()}
          onJumpSignalTime={(sig, t) => void store.jumpToSignalTime(sig, t)}
          onAddSignalsToWave={(paths) => void store.addSignalsToWaveform(paths)}
        />
      ),
    }),
    [
      workspace,
      waveform,
      sourcePath,
      sourceText,
      sourceLine,
      selectedSignal,
      radix,
      theme,
      allSignals,
      traceGroups,
      traceSignalConfigs,
      expandedBuses,
      store.runGeneration,
      coverageReport,
      powerReport,
      assertionsReport,
      diagnosticsReport,
      uvmReport,
      activeForces,
      breakpoints,
      copilotMessages,
      copilotThreads,
      activeThreadId,
      copilotSettings,
      copilotMetrics,
      aiLoading,
      aiProgressLabel,
      ollamaStatus,
    ],
  );

  const [bottomStripExpanded, setBottomStripExpanded] = useState(false);
  const [bottomStripTab, setBottomStripTab] = useState<BottomTabId>("tcl");
  const lastTclEcho = useStudioCrossProbe((s) => s.lastTclEcho);
  const tclHistory = useStudioCrossProbe((s) => s.tclHistory);
  const traceHops = useStudioCrossProbe((s) => s.traceHops);

  useEffect(() => {
    const vp = workspace?.ui_state.viewport;
    if (vp) syncStudioCursor(vp.cursor_primary ?? null, vp.cursor_secondary ?? null);
  }, [workspace?.ui_state.viewport.cursor_primary, workspace?.ui_state.viewport.cursor_secondary]);

  useEffect(() => {
    syncStudioSourceFocus(sourcePath, sourceLine);
  }, [sourcePath, sourceLine]);

  useEffect(() => {
    syncStudioSignalSelection(selectedSignal, sourcePath, sourceLine);
  }, [selectedSignal, sourcePath, sourceLine]);

  const handleBottomTcl = useCallback(
    (rawCmd: string) => {
      const cmd = rawCmd.trim();
      if (!cmd) return;
      echoStudioTcl(cmd, "console");
      const parts = cmd.split(/\s+/);
      const verb = parts[0]?.toLowerCase() ?? "";
      if (verb === "run") {
        if (parts[1] === "-all") {
          void store.simControl("run_to_end");
          return;
        }
        const n = Number.parseInt((parts[1] ?? "50").replace(/[^\d]/g, ""), 10);
        void store.simControl("run_ticks", Number.isFinite(n) && n > 0 ? n : 50);
      } else if (verb === "step") {
        void store.simControl(parts[1] === "-delta" ? "step_delta" : "step_time");
      } else if (verb === "reset") {
        void store.simControl("reset");
      } else if (verb === "stop") {
        void store.simControl("stop");
      } else if (verb === "force" && parts[1] && parts[2]) {
        void store.forceSignal(parts[1], parts[2]);
      } else if (verb === "deposit" && parts[1] && parts[2]) {
        void store.depositSignal(parts[1], parts[2]);
      } else if (verb === "release" && parts[1]) {
        void store.releaseSignal(parts[1]);
      } else if (verb === "drivers" && parts[1]) {
        void store.runCone(parts[1]);
      } else if (verb === "loads" && parts[1]) {
        void store.runTraceLoads(parts[1]);
      } else if (verb === "xorigin" && parts[1]) {
        void store.runXOrigin(parts[1]);
      } else {
        useStudioStore.setState({ statusMessage: `Tcl: ${cmd}` });
      }
    },
    [store],
  );

  const bottomMessages: WorkbenchMessage[] = useMemo(() => {
    const items = diagnosticsReport?.items ?? [];
    return items.map((d, idx) => ({
      id: `diag-${idx}-${d.code}`,
      severity: d.severity === "error" ? "error" : d.severity === "warning" ? "warn" : "info",
      sourceId: d.code || "DIAG",
      text: d.message,
      file: d.file || undefined,
      line: d.line > 0 ? d.line : undefined,
    }));
  }, [diagnosticsReport]);

  const rev = workspace?.ui_state.revision ?? 0;
  const inProcessMas = isNativeInProcessBridge();
  const driverLabel = workspace?.driver_port
    ? `127.0.0.1:${workspace.driver_port} • rev #${rev}`
    : inProcessMas
      ? `sandboxed • rev #${rev}`
      : `driver: off • rev #${rev}`;
  const mcpMailbox = workspace?.mcp_bridge;
  const mcpLabel = mcpMailbox?.enabled
    ? mcpMailbox.commands_processed > 0
      ? `MCP: live (${mcpMailbox.commands_processed})`
      : "MCP: live"
    : "MCP: off";
  const ollamaDotClass = aiLoading
    ? "busy"
    : ollamaStatus?.reachable
      ? "online"
      : ollamaStatus?.checked
        ? "offline"
        : "";
  const displayedModel =
    copilotSettings.selected_model ??
    ollamaStatus?.selected_model ??
    ollamaStatus?.active_model ??
    ollamaStatus?.models[0] ??
    "online";
  const ollamaPillLabel = aiLoading
    ? "Ollama: thinking…"
    : ollamaStatus?.reachable
      ? `Ollama: ${displayedModel}`
      : ollamaStatus?.checked
        ? "Ollama: offline"
        : "Ollama: checking…";

  return (
    <div className={`app ${isMcpAppSurface ? "mcp-app-mode" : ""}`}>
      <MenuBar menus={menus} macOverlay={isNativeMacOsRuntime()}>
        <ContextBar
          workspace={workspace}
          radix={radix}
          simBusy={simBusy}
          activeDockPanel={activeDockPanel}
          breakpointCount={breakpoints.filter((b) => b.enabled).length}
          diagnosticErrorCount={diagnosticsReport?.error_count ?? 0}
          assertionFailCount={assertionFailCount}
          onInspectFailure={inspectFailure}
          onLoadDemo={(d) => void store.loadDemo(d)}
          onPickFile={() => void store.pickAndLoadFile()}
          onSimControl={(act, ticks) => void store.simControl(act, ticks)}
          onOpenWhatIf={() => store.openWhatIf(selectedSignal, "whatif")}
          onZoomIn={() => void store.zoomBy(0.65)}
          onZoomOut={() => void store.zoomBy(1.5)}
          onFitAll={() => void store.fitAll()}
          onRadixChange={(r) => store.setRadix(r)}
          onOpenDiff={() => store.setDiffModalOpen(true)}
          onSaveLayout={() => store.saveSvppwLayout()}
          onLoadLayoutJson={(txt) => void store.loadSvppwLayout(txt)}
          onOpenPanel={(panel) => store.openDockPanel(panel)}
        />

        {/* Pane Visibility + Theme + Command Palette + Shortcuts */}
        <div className="toolbar-right-cluster">
          <div className="seg-group" role="group" aria-label="Pane visibility" data-testid="pane-layout-toggles">
            <button
              type="button"
              className={`ico-btn ${paneVisibility.left ? "ico-active" : ""}`}
              aria-label="Toggle svTree sidebar"
              aria-pressed={paneVisibility.left}
              data-testid="tb-toggle-left"
              title="Toggle svTree Sidebar (⌘B)"
              onClick={() => setPaneVisibility((v) => ({ ...v, left: !v.left }))}
            >
              <PaneLeftIcon active={paneVisibility.left} />
            </button>
            <button
              type="button"
              className={`ico-btn ${paneVisibility.bottom ? "ico-active" : ""}`}
              aria-label="Toggle Bottom panel"
              aria-pressed={paneVisibility.bottom}
              data-testid="tb-toggle-bottom"
              title="Toggle Bottom Panel: svSource & svCone (⌘J)"
              onClick={() => setPaneVisibility((v) => ({ ...v, bottom: !v.bottom }))}
            >
              <PaneBottomIcon active={paneVisibility.bottom} />
            </button>
            <button
              type="button"
              className={`ico-btn ${paneVisibility.right ? "ico-active" : ""}`}
              aria-label="Toggle svAgent pane"
              aria-pressed={paneVisibility.right}
              data-testid="tb-toggle-right"
              title="Toggle svAgent Pane (⌥⌘B)"
              onClick={() => setPaneVisibility((v) => ({ ...v, right: !v.right }))}
            >
              <PaneRightIcon active={paneVisibility.right} />
            </button>
          </div>

          <div className="seg-group" role="group" aria-label="Appearance and help">
            <button
              type="button"
              className="ico-btn"
              aria-label="Toggle Dark Mode"
              aria-pressed={theme === "workbench-dark"}
              data-testid="tb-theme-toggle"
              title="Toggle Silicon Slate Dark Mode (T)"
              onClick={() => store.toggleTheme()}
            >
              <ThemeIcon />
            </button>
            <button
              type="button"
              className="ico-btn"
              aria-label="Command Palette"
              data-testid="tb-command-palette"
              onClick={() => store.setPaletteOpen(true)}
              title="Open Command Palette (⌘K)"
            >
              <CommandIcon />
            </button>
            <button
              type="button"
              className="ico-btn"
              aria-label="Keyboard shortcuts"
              data-testid="tb-shortcuts"
              onClick={() => store.setShortcutsOpen(true)}
              title="Keyboard & Workflow Guide (?)"
            >
              <HelpIcon />
            </button>
          </div>
        </div>
      </MenuBar>

      {(statusMessage || errorMessage) && (
        <div className="toast-region" data-testid="studio-toast" role="status" aria-live="polite">
          <div className={`banner ${errorMessage ? "banner-err" : "banner-ok"} small`}>
            <span className="banner-dot" aria-hidden="true" />
            <span className="mono">{errorMessage ?? statusMessage}</span>
            <button
              type="button"
              className="btn small"
              aria-label="Dismiss notification"
              onClick={() => store.clearBanner()}
            >
              ×
            </button>
          </div>
        </div>
      )}

      {!showWelcome && (
        <DebugStoryStrip
          workspace={workspace}
          focusMode={focusMode}
          selectedSignal={selectedSignal}
          sourcePath={sourcePath}
          sourceLine={sourceLine}
          assertionFailCount={assertionFailCount}
          activeForceCount={activeForces.length}
          onJumpWave={() => store.openDockPanel("waveform")}
          onJumpSource={() => {
            if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
            store.openDockPanel("source");
          }}
          onJumpCone={() => {
            if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
            store.openDockPanel("cone");
          }}
          onJumpAssertions={() => {
            store.setFocusMode("signoff");
            store.openDockPanel("assertions");
          }}
          onOpenWhatIf={() => store.openWhatIf(selectedSignal, "whatif")}
        />
      )}

      <main className="workbench-host">
        {showWelcome ? (
          <WelcomePane
            driverPort={workspace?.driver_port ?? null}
            inProcessBridge={inProcessMas}
            onLoadDemo={(d) => void store.loadDemo(d)}
            onLoadFile={(p) => void store.loadFile(p)}
            onPickFile={() => void store.pickAndLoadFile()}
            onReturnToWorkbench={() => store.setShowWelcome(false)}
            onOpenPalette={() => store.setPaletteOpen(true)}
          />
        ) : (
          <>
            <nav className="activity-rail" data-testid="activity-rail" aria-label="Workbench views">
              <div className="focus-mode-group" role="group" aria-label="Focus modes" data-testid="focus-mode-group">
                <button
                  type="button"
                  className={`rail-btn focus-mode-btn ${focusMode === "debug" ? "active" : ""}`}
                  data-testid="focus-mode-debug"
                  aria-label="Focus Mode: Debug Wave"
                  aria-pressed={focusMode === "debug"}
                  title="Focus Mode: Debug Wave (⌥1)"
                  onClick={() => store.setFocusMode("debug")}
                >
                  <WaveRailIcon size={14} />
                  <span className="focus-mode-tag">DBG</span>
                </button>
                <button
                  type="button"
                  className={`rail-btn focus-mode-btn ${focusMode === "uvm" ? "active" : ""}`}
                  data-testid="focus-mode-uvm"
                  aria-label="Focus Mode: UVM & RAL"
                  aria-pressed={focusMode === "uvm"}
                  title="Focus Mode: UVM & RAL (⌥2)"
                  onClick={() => store.setFocusMode("uvm")}
                >
                  <UvmRailIcon size={14} />
                  <span className="focus-mode-tag">UVM</span>
                </button>
                <button
                  type="button"
                  className={`rail-btn focus-mode-btn ${focusMode === "signoff" ? "active" : ""}`}
                  data-testid="focus-mode-signoff"
                  aria-label="Focus Mode: Signoff"
                  aria-pressed={focusMode === "signoff"}
                  title="Focus Mode: Signoff — Coverage, SVA & UPF (⌥3)"
                  onClick={() => store.setFocusMode("signoff")}
                >
                  <CoverageIcon size={14} />
                  <span className="focus-mode-tag">SIG</span>
                  {assertionFailCount > 0 && <span className="rail-dot err" />}
                </button>
                <button
                  type="button"
                  className={`rail-btn focus-mode-btn ${focusMode === "whatif" ? "active" : ""}`}
                  data-testid="focus-mode-whatif"
                  aria-label="Focus Mode: What-If & Replay"
                  aria-pressed={focusMode === "whatif"}
                  title="Focus Mode: What-If & Replay (⌥4)"
                  onClick={() => store.setFocusMode("whatif")}
                >
                  <WhatIfIcon size={14} />
                  <span className="focus-mode-tag">WIF</span>
                </button>
              </div>

              <span className="rail-sep" aria-hidden="true" />

              <button
                type="button"
                className={`rail-btn ${paneVisibility.left ? "active" : ""}`}
                data-testid="rail-tree"
                aria-label="Focus svTree"
                title="svTree Design Explorer (⌘B)"
                onClick={() => {
                  if (!paneVisibility.left) setPaneVisibility((v) => ({ ...v, left: true }));
                  store.openDockPanel("tree");
                }}
              >
                <TreeRailIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "waveform" ? "active" : ""}`}
                data-testid="rail-wave"
                aria-label="Focus svWave"
                title="svWave Waveform Viewer"
                onClick={() => store.openDockPanel("waveform")}
              >
                <WaveRailIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "source" ? "active" : ""}`}
                data-testid="rail-source"
                aria-label="Focus svSource"
                title="svSource RTL Viewer"
                onClick={() => {
                  if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
                  store.openDockPanel("source");
                }}
              >
                <SourceRailIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "cone" ? "active" : ""}`}
                data-testid="rail-cone"
                aria-label="Focus svCone"
                title="svCone Causal Schematic"
                onClick={() => {
                  if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
                  store.openDockPanel("cone");
                }}
              >
                <ConeIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "console" ? "active" : ""}`}
                data-testid="rail-console"
                aria-label="Focus svConsole"
                title="svConsole Evidence & Simulation Log"
                onClick={() => {
                  if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
                  store.openDockPanel("console");
                }}
              >
                <ConsoleRailIcon size={15} />
              </button>

              <span className="rail-sep" aria-hidden="true" />

              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "uvm" ? "active" : ""}`}
                data-testid="rail-uvm"
                aria-label="Focus svUVM"
                title="svUVM Hierarchy & RAL Register Map"
                onClick={() => store.openDockPanel("uvm")}
              >
                <UvmRailIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "coverage" ? "active" : ""}`}
                data-testid="rail-cov"
                aria-label="Focus svCov"
                title="svCov Coverage & UCIS"
                onClick={() => store.openDockPanel("coverage")}
              >
                <CoverageIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "assertions" ? "active" : ""}`}
                data-testid="rail-assert"
                aria-label="Focus svAssert"
                title="svAssert SVA Assertions"
                onClick={() => store.openDockPanel("assertions")}
              >
                <AssertionsIcon size={15} />
                {assertionFailCount > 0 && <span className="rail-dot err" />}
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "power" ? "active" : ""}`}
                data-testid="rail-power"
                aria-label="Focus svPower"
                title="svPower UPF 3.1 Power Domains"
                onClick={() => store.openDockPanel("power")}
              >
                <PowerIcon size={15} />
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "diagnostics" ? "active" : ""}`}
                data-testid="rail-diag"
                aria-label="Focus svDiag"
                title="svDiag Compiler Diagnostics"
                onClick={() => store.openDockPanel("diagnostics")}
              >
                <DiagnosticsIcon size={15} />
                {(diagnosticsReport?.error_count ?? 0) > 0 && <span className="rail-dot err" />}
              </button>
              <button
                type="button"
                className={`rail-btn ${activeDockPanel === "breakpoints" ? "active" : ""}`}
                data-testid="rail-debug"
                aria-label="Focus svDebug"
                title="svDebug Breakpoints & Forces (B)"
                onClick={() => store.openDockPanel("breakpoints")}
              >
                <BreakpointIcon size={15} />
                {breakpoints.some((b) => b.enabled) && <span className="rail-dot warn" />}
              </button>

              <span className="spacer" />

              <button
                type="button"
                className={`rail-btn ${layoutPreset === "wide-wave" ? "active" : ""}`}
                data-testid="rail-wide-wave"
                aria-label="Toggle Wide svWave layout"
                title="Switch between Debug and Wide svWave layout"
                onClick={() =>
                  store.setLayoutPreset(layoutPreset === "wide-wave" ? "debug" : "wide-wave")
                }
              >
                <WideWaveLayoutIcon size={15} />
              </button>
            </nav>

            <WorkbenchDock
              preset={layoutPreset}
              slots={slots}
              dark={getThemeById(theme).colorScheme === "dark"}
              activePanel={activeDockPanel}
              paneVisibility={paneVisibility}
            />
          </>
        )}
      </main>

      {!showWelcome && (
        <BottomStrip
          expanded={bottomStripExpanded}
          onExpandedChange={setBottomStripExpanded}
          activeTab={bottomStripTab}
          onTabChange={setBottomStripTab}
          lastTclEcho={lastTclEcho}
          tclHistory={tclHistory}
          onRunTcl={handleBottomTcl}
          selectionSummary={selectedSignal ?? ""}
          engineStatusText={simBusy ? "Running…" : workspace?.sim_control.available ? "Live Sim" : "Wave"}
          traceHops={traceHops}
          onSelectTraceHop={(hop) => {
            if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
            store.openDockPanel("source");
            void store.focusSource(hop.file, hop.line);
          }}
          messages={bottomMessages}
          onSelectMessage={(msg) => {
            if (msg.file && msg.line) {
              if (!paneVisibility.bottom) setPaneVisibility((v) => ({ ...v, bottom: true }));
              store.openDockPanel("source");
              void store.focusSource(msg.file, msg.line);
            }
          }}
          logLines={
            [
              statusMessage ? `[status] ${statusMessage}` : "",
              errorMessage ? `[error] ${errorMessage}` : "",
              ...tclHistory.map((c) => `> ${c}`),
            ].filter(Boolean)
          }
        />
      )}

      <footer className="statusbar small mono">
        <span className="strong">{workspace?.title ?? "SV++"}</span>
        <span className="muted">
          {workspace ? `${workspace.signal_count} signals · end_time=${workspace.end_time} ticks` : "Initializing…"}
        </span>
        <span className="spacer" />
        {(!inProcessMas || paneVisibility.right || ollamaStatus?.reachable) && (
          <button
            type="button"
            className="driver-pill status-pill-compact ollama-pill mono small"
            data-testid="ollama-status-pill"
            onClick={() => void store.checkOllamaStatus(true)}
            title={
              ollamaStatus?.reachable
                ? `Local Ollama (${ollamaStatus.url}) · models: ${ollamaStatus.models.join(", ") || "none"}. Click to refresh.`
                : `Local Ollama (${workspace?.ollama_url ?? "http://127.0.0.1:11434"})${ollamaStatus?.error ? ` · ${ollamaStatus.error}` : ""}. Click to re-check.`
            }
          >
            <span className={`driver-dot ${ollamaDotClass}`} />
            <span>{ollamaPillLabel}</span>
          </button>
        )}

        {(!inProcessMas || mcpMailbox?.enabled) && (
          <span
            className="driver-pill status-pill-compact mcp-pill mono small"
            data-testid="mcp-bridge-pill"
            title={
              mcpMailbox?.enabled
                ? `Live atomic MCP mailbox bridge: ${mcpMailbox.dir ?? "~/.svpp/live-bridge"}${mcpMailbox.last_command ? ` · last: ${mcpMailbox.last_command}` : ""}`
                : "MCP mailbox bridge disabled (--no-bridge)"
            }
          >
            <span className={`driver-dot ${mcpMailbox?.enabled ? "online" : ""}`} />
            <span>{mcpLabel}</span>
          </span>
        )}

        <span
          className="driver-pill status-pill-compact mono small"
          data-testid="driver-status-pill"
          title={
            inProcessMas
              ? "In-process macOS App Sandbox bridge (zero open listening ports)"
              : "Live loopback AI UI driver status"
          }
        >
          <span className={`driver-dot ${workspace?.driver_port || inProcessMas ? "online" : ""}`} />
          {driverLabel}
        </span>
        <span className="muted" style={{ marginLeft: 8 }}>
          {isTauriRuntime()
            ? inProcessMas
              ? "C++23 Native Host (In-Process)"
              : `C++23 Native Host (${sseMode.toUpperCase()})`
            : isMcpAppSurface
              ? "MCP App (SEP-1865)"
              : "Web Preview"}
        </span>
      </footer>

      <CommandPalette
        open={paletteOpen}
        commands={paletteCommands}
        onClose={() => store.setPaletteOpen(false)}
      />

      <ShortcutSheet
        open={shortcutsOpen}
        onClose={() => store.setShortcutsOpen(false)}
      />

      <WhatIfDrawer
        open={whatIfOpen}
        initialTab={whatIfInitialTab}
        signals={allSignals}
        initialSignal={whatIfTargetSignal}
        defaultStartTime={
          workspace?.sim_control.finished
            ? (workspace?.ui_state.viewport.cursor_primary ?? 0)
            : (workspace?.sim_control.time ?? 0)
        }
        simFinished={workspace?.sim_control.finished ?? true}
        simAvailable={workspace?.sim_control.available ?? false}
        loading={whatIfLoading}
        result={whatIfResult}
        activeForces={activeForces}
        onClose={() => store.setWhatIfOpen(false)}
        onRun={(forces, ticks, atTime) => void store.runWhatIf(forces, ticks, atTime)}
        onJumpSignal={(path, tStart, tEnd) => void store.jumpToWhatIfSignal(path, tStart, tEnd)}
        onForceSignal={(p, v) => void store.forceSignal(p, v)}
        onDepositSignal={(p, v) => void store.depositSignal(p, v)}
        onReleaseSignal={(p) => void store.releaseSignal(p)}
      />

      {diffModalOpen && (
        <div
          className="palette-backdrop"
          onMouseDown={(e) => {
            if (e.target === e.currentTarget) store.setDiffModalOpen(false);
          }}
        >
          <div className="diff-modal" role="dialog" aria-modal="true" aria-label="Diff Traces">
            <div className="shortcut-head">
              <div>
                <h2 className="shortcut-title">Compare Traces (diff_traces)</h2>
                <p className="shortcut-sub dim small">
                  Detect T_div divergence and 4-state signal mismatches between reference and DUT traces.
                </p>
              </div>
              <button type="button" className="btn small" onClick={() => store.setDiffModalOpen(false)}>
                Esc
              </button>
            </div>
            <form
              className="diff-modal-body"
              onSubmit={(e) => {
                e.preventDefault();
                if (!diffRef.trim()) return;
                void store.runDiff(diffRef.trim(), diffDut.trim() || undefined, diffClk.trim() || undefined);
              }}
            >
              <label className="modal-field small">
                <span>Reference Trace (.vcd / .fst / .sv)</span>
                <div style={{ display: "flex", gap: 6 }}>
                  <input
                    className="welcome-input mono"
                    style={{ flex: 1 }}
                    placeholder="/path/to/golden_ref.vcd"
                    value={diffRef}
                    onChange={(e) => setDiffRef(e.target.value)}
                  />
                  <button
                    type="button"
                    className="btn small"
                    onClick={() => {
                      void backend
                        .pickNativeFile()
                        .then((p) => {
                          if (p) setDiffRef(p);
                        })
                        .catch((err) => {
                          useStudioStore.setState({ errorMessage: String(err) });
                        });
                    }}
                  >
                    Browse…
                  </button>
                </div>
              </label>
              <label className="modal-field small">
                <span>DUT Trace (optional — defaults to active workspace)</span>
                <div style={{ display: "flex", gap: 6 }}>
                  <input
                    className="welcome-input mono"
                    style={{ flex: 1 }}
                    placeholder="Leave blank to compare against active workspace"
                    value={diffDut}
                    onChange={(e) => setDiffDut(e.target.value)}
                  />
                  <button
                    type="button"
                    className="btn small"
                    onClick={() => {
                      void backend
                        .pickNativeFile()
                        .then((p) => {
                          if (p) setDiffDut(p);
                        })
                        .catch((err) => {
                          useStudioStore.setState({ errorMessage: String(err) });
                        });
                    }}
                  >
                    Browse…
                  </button>
                </div>
              </label>
              <label className="modal-field small">
                <span>Clock Signal (optional posedge sampling)</span>
                <input
                  className="welcome-input mono"
                  placeholder="e.g. top.clk"
                  value={diffClk}
                  onChange={(e) => setDiffClk(e.target.value)}
                />
              </label>
              <div className="diff-modal-actions">
                <button type="button" className="btn" onClick={() => store.setDiffModalOpen(false)}>
                  Cancel
                </button>
                <button type="submit" className="btn welcome-primary-btn" disabled={!diffRef.trim()}>
                  Run diff_traces
                </button>
              </div>
            </form>
          </div>
        </div>
      )}

      <input
        ref={sessionImportRef}
        type="file"
        accept={importKind === "gtkw" ? ".gtkw,.txt" : ".svpp-session,.svppw,.json"}
        data-testid="session-import-input"
        style={{ display: "none" }}
        onChange={(e) => {
          const f = e.target.files?.[0];
          e.target.value = "";
          if (!f) return;
          void f
            .text()
            .then((txt) => {
              if (importKind === "gtkw" || f.name.endsWith(".gtkw")) {
                void store.importGtkw(txt);
              } else if (f.name.endsWith(".svppw")) {
                void store.loadSvppwLayout(txt);
              } else {
                void store.importSession(txt);
              }
            })
            .catch((err) => {
              useStudioStore.setState({ errorMessage: String(err) });
            });
        }}
      />
    </div>
  );
}
