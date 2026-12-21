// =============================================================================
// apps/svpp-studio/src/testing/studioAutomationBus.ts
// Typed Studio Command Bus & Inspection Handle (`window.__SVPP_STUDIO__`)
// =============================================================================
// Implements the Arrange-Act-Assert automation boundary for SV++ verification:
// - Arrange via typed `dispatch(cmd, params)` commands (no brittle setup clicks)
// - Act via real pointer/keyboard events in CDP / Playwright / Vitest
// - Assert via `getState()`, `getDockviewSnapshot()`, and `getCanvasAudit()`

import type { DockviewApi } from "dockview";
import type { PaneVisibility } from "../components/WorkbenchDock";
import { useStudioStore } from "../store/studioStore";
import type { ThemeId } from "../themes";
import type { DemoKey, LayoutPreset, Radix, SimControlAction } from "../types";
import {
  type CanvasAuditStats,
  getGlobalCanvasAudit,
  resetGlobalCanvasAudit,
} from "../waveform/validatingCanvasProxy";

/** Dimensions and active status of a single mounted Dockview panel. */
export interface DockviewPanelMetrics {
  id: string;
  title: string;
  width: number;
  height: number;
  isActive: boolean;
}

/** Structural snapshot of the live Dockview workspace grid. */
export interface DockviewSnapshot {
  mounted: boolean;
  panelCount: number;
  groupCount: number;
  panels: DockviewPanelMetrics[];
  serializedValid: boolean;
}

/** Serializable workbench state snapshot exposed to automated test harnesses. */
export interface StudioStateSnapshot {
  theme: ThemeId;
  layoutPreset: LayoutPreset;
  paneVisibility: PaneVisibility;
  radix: Radix;
  selectedSignal: string | null;
  demoKey: string | null;
  signalCount: number;
  endTime: number;
  viewport: {
    t_start: number;
    t_end: number;
    cursor_primary: number | null;
    cursor_secondary: number | null;
  } | null;
  simControl: {
    available: boolean;
    time: number;
    delta_count: number;
    finished: boolean;
    stop_reason: string;
  } | null;
  markerCount: number;
  traceGroupCount: number;
  traceSignalConfigs: Record<string, unknown>;
  breakpointCount: number;
  activeForceCount: number;
  copilotMessageCount: number;
  aiLoading: boolean;
  paletteOpen: boolean;
  shortcutsOpen: boolean;
  whatIfOpen: boolean;
  statusMessage: string | null;
  errorMessage: string | null;
  activeDockPanel: string | null;
  watchedSignals: string[];
  sourceLine: number;
  showSvaOverlay: boolean;
  showUpfOverlay: boolean;
  showDiffOverlay: boolean;
  marchingMode: boolean;
  diffMismatchCount: number;
  uvmRalCount: number;
  lastVerifyVerdict: string | null;
  lastActiveLoadsCount: number;
  canvasAudit: CanvasAuditStats;
}

/** Global automation handle mounted on `window.__SVPP_STUDIO__`. */
export interface StudioAutomationHandle {
  version: "1.0";
  getState: () => StudioStateSnapshot;
  getDockviewSnapshot: () => DockviewSnapshot;
  getCanvasAudit: () => CanvasAuditStats;
  resetCanvasAudit: () => void;
  dispatch: (command: string, params?: Record<string, unknown>) => Promise<unknown>;
}

let activeDockApi: DockviewApi | null = null;
let paneVisGetter: () => PaneVisibility = () => ({ left: true, bottom: true, right: false });
let paneVisSetter: (updater: (prev: PaneVisibility) => PaneVisibility) => void = () => {};

/** Registers the mounted Dockview API instance with the automation bus. */
export function registerDockviewApiForAutomation(api: DockviewApi | null): void {
  activeDockApi = api;
}

/** Registers pane-visibility getter/setter callbacks with the automation bus. */
export function registerPaneVisibilityForAutomation(
  getter: () => PaneVisibility,
  setter: (updater: (prev: PaneVisibility) => PaneVisibility) => void,
): void {
  paneVisGetter = getter;
  paneVisSetter = setter;
}

/** Captures a structural snapshot of all currently mounted Dockview panels and groups. */
export function getDockviewSnapshot(): DockviewSnapshot {
  const api = activeDockApi;
  if (!api) {
    return { mounted: false, panelCount: 0, groupCount: 0, panels: [], serializedValid: false };
  }
  const panels: DockviewPanelMetrics[] = api.panels.map((p) => ({
    id: p.id,
    title: p.title ?? p.id,
    width: Math.round(p.api.width),
    height: Math.round(p.api.height),
    isActive: p.api.isActive,
  }));
  let serializedValid = false;
  try {
    const json = api.toJSON();
    serializedValid = Boolean(json && typeof json === "object" && json.grid);
  } catch {
    serializedValid = false;
  }
  return {
    mounted: true,
    panelCount: panels.length,
    groupCount: api.groups.length,
    panels,
    serializedValid,
  };
}

/** Captures a flattened snapshot of store state, pane visibility, and Canvas2D audit stats. */
export function getStudioStateSnapshot(): StudioStateSnapshot {
  const s = useStudioStore.getState();
  return {
    theme: s.theme,
    layoutPreset: s.layoutPreset,
    paneVisibility: paneVisGetter(),
    radix: s.radix,
    selectedSignal: s.selectedSignal,
    demoKey: s.workspace?.demo_key ?? null,
    signalCount: s.workspace?.signal_count ?? 0,
    endTime: s.workspace?.end_time ?? 0,
    viewport: s.workspace?.ui_state.viewport ?? null,
    simControl: s.workspace?.sim_control
      ? {
          available: s.workspace.sim_control.available,
          time: s.workspace.sim_control.time,
          delta_count: s.workspace.sim_control.delta_count,
          finished: s.workspace.sim_control.finished,
          stop_reason: s.workspace.sim_control.stop_reason,
        }
      : null,
    markerCount: s.waveMarkers.length,
    traceGroupCount: s.traceGroups.length,
    traceSignalConfigs: { ...s.traceSignalConfigs },
    breakpointCount: s.breakpoints.length,
    activeForceCount: s.activeForces.length,
    copilotMessageCount: s.copilotMessages.length,
    aiLoading: s.aiLoading,
    paletteOpen: s.paletteOpen,
    shortcutsOpen: s.shortcutsOpen,
    whatIfOpen: s.whatIfOpen,
    statusMessage: s.statusMessage,
    errorMessage: s.errorMessage,
    activeDockPanel: s.activeDockPanel,
    watchedSignals: [...(s.workspace?.ui_state.watched_signals ?? [])],
    sourceLine: s.sourceLine,
    showSvaOverlay: s.showSvaOverlay,
    showUpfOverlay: s.showUpfOverlay,
    showDiffOverlay: s.showDiffOverlay,
    marchingMode: s.marchingMode,
    diffMismatchCount: s.diffOverlay?.mismatch_count ?? 0,
    uvmRalCount: s.uvmReport?.ral_registers.length ?? 0,
    lastVerifyVerdict: s.lastVerifyReceipt?.verdict ?? null,
    lastActiveLoadsCount: s.lastActiveLoads?.count ?? 0,
    canvasAudit: getGlobalCanvasAudit(),
  };
}

/** Executes a typed workbench command through the automation bus for E2E/unit test setup. */
export async function dispatchStudioCommand(
  command: string,
  params: Record<string, unknown> = {},
): Promise<unknown> {
  const s = useStudioStore.getState();
  switch (command) {
    case "setTheme":
      s.setTheme(String(params.theme) as ThemeId);
      return { ok: true, theme: useStudioStore.getState().theme };
    case "setLayoutPreset":
      s.setLayoutPreset(String(params.preset) as LayoutPreset);
      return { ok: true, preset: useStudioStore.getState().layoutPreset };
    case "setPaneVisibility":
      paneVisSetter((prev) => ({
        left: typeof params.left === "boolean" ? params.left : prev.left,
        bottom: typeof params.bottom === "boolean" ? params.bottom : prev.bottom,
        right: typeof params.right === "boolean" ? params.right : prev.right,
      }));
      return { ok: true, paneVisibility: paneVisGetter() };
    case "selectSignal":
      s.selectSignal(params.path === null ? null : String(params.path));
      return { ok: true, selectedSignal: useStudioStore.getState().selectedSignal };
    case "setRadix":
      s.setRadix(String(params.radix) as Radix);
      return { ok: true, radix: useStudioStore.getState().radix };
    case "openPanel":
      s.openDockPanel(String(params.panel));
      return { ok: true, activeDockPanel: useStudioStore.getState().activeDockPanel };
    case "loadDemo":
      await s.loadDemo(String(params.demo) as DemoKey);
      return { ok: true, demoKey: useStudioStore.getState().workspace?.demo_key ?? null };
    case "focusTime":
      await s.focusTime(
        Number(params.tStart ?? 0),
        Number(params.tEnd ?? 100),
        params.c1 === null || params.c1 === undefined ? null : Number(params.c1),
        params.c2 === null || params.c2 === undefined ? null : Number(params.c2),
      );
      return { ok: true, viewport: useStudioStore.getState().workspace?.ui_state.viewport ?? null };
    case "fitAll":
      await s.fitAll();
      return { ok: true, viewport: useStudioStore.getState().workspace?.ui_state.viewport ?? null };
    case "simControl":
      await s.simControl(
        String(params.action) as SimControlAction,
        params.ticks !== undefined ? Number(params.ticks) : undefined,
      );
      return { ok: true, simControl: useStudioStore.getState().workspace?.sim_control ?? null };
    case "clearBanner":
      s.clearBanner();
      return { ok: true };
    case "setPaletteOpen":
      s.setPaletteOpen(Boolean(params.open));
      return { ok: true, paletteOpen: useStudioStore.getState().paletteOpen };
    case "exportGtkw":
      return { ok: true, gtkw: s.exportGtkw(false) };
    case "importGtkw":
      await s.importGtkw(String(params.text ?? ""));
      return { ok: true, watchedSignals: useStudioStore.getState().workspace?.ui_state.watched_signals ?? [] };
    case "exportSession":
      return { ok: true, session: s.exportSession(false) };
    case "importSession":
      await s.importSession(String(params.text ?? ""));
      return { ok: true, watchedSignals: useStudioStore.getState().workspace?.ui_state.watched_signals ?? [] };
    case "reloadWorkspace":
      await s.reloadWorkspace();
      return { ok: true, watchedSignals: useStudioStore.getState().workspace?.ui_state.watched_signals ?? [] };
    case "traceActiveLoads": {
      const res = await s.runTraceLoads(
        String(params.signal ?? s.selectedSignal ?? ""),
        params.time !== undefined ? Number(params.time) : undefined,
      );
      return { ok: true, loads: res };
    }
    case "setOverlayToggles":
      if (typeof params.sva === "boolean") s.setShowSvaOverlay(params.sva);
      if (typeof params.upf === "boolean") s.setShowUpfOverlay(params.upf);
      if (typeof params.diff === "boolean") s.setShowDiffOverlay(params.diff);
      return {
        ok: true,
        showSvaOverlay: useStudioStore.getState().showSvaOverlay,
        showUpfOverlay: useStudioStore.getState().showUpfOverlay,
        showDiffOverlay: useStudioStore.getState().showDiffOverlay,
      };
    case "rewindToTime": {
      const res = await s.rewindToTime(Number(params.time ?? 0));
      return { ok: true, rewind: res };
    }
    case "setMarchingMode":
      s.setMarchingMode(Boolean(params.enabled));
      return { ok: true, marchingMode: useStudioStore.getState().marchingMode };
    case "setSignalDecoder":
      s.setSignalConfig(String(params.signal ?? ""), {
        decoder: String(params.decoder ?? "none") as import("../types").TraceDecoderId,
      });
      return { ok: true, configs: useStudioStore.getState().traceSignalConfigs };
    case "refreshUvm":
      await s.refreshUvm();
      return { ok: true, uvm: useStudioStore.getState().uvmReport };
    case "verifyRtlPatch": {
      const receipt = await s.verifyRtlPatch(
        String(params.path ?? "patched.sv"),
        String(params.source ?? ""),
      );
      return { ok: true, receipt };
    }
    case "setDiffOverlay":
      useStudioStore.setState({
        diffOverlay: (params.overlay as import("../types").DiffOverlayPayload) ?? null,
      });
      return { ok: true, mismatchCount: useStudioStore.getState().diffOverlay?.mismatch_count ?? 0 };
    default:
      throw new Error(`Unknown StudioCommandBus command: ${command}`);
  }
}

/** Installs the `window.__SVPP_STUDIO__` inspection and command handle. */
export function installStudioAutomationBus(): StudioAutomationHandle {
  const handle: StudioAutomationHandle = {
    version: "1.0",
    getState: getStudioStateSnapshot,
    getDockviewSnapshot,
    getCanvasAudit: getGlobalCanvasAudit,
    resetCanvasAudit: resetGlobalCanvasAudit,
    dispatch: dispatchStudioCommand,
  };
  if (typeof window !== "undefined") {
    (window as unknown as { __SVPP_STUDIO__?: StudioAutomationHandle }).__SVPP_STUDIO__ = handle;
  }
  return handle;
}
