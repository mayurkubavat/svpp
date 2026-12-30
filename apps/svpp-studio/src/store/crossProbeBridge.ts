// Shared @silicon/workbench-kit cross-probing bridge for SV++ Studio.
// Synchronizes cursor (@C1/@C2), selected signal, RTL source focus, trace hops,
// and reproducible Tcl command echoing across all panes.

import { useStore } from "zustand";
import {
  createCrossProbeStore,
  type CrossProbeEvent,
  type PerspectiveId,
  type TraceHop,
  type WorkbenchCrossProbeState,
} from "@silicon/workbench-kit";
import type { FocusMode } from "../types";

/** Singleton cross-probing store instance shared across SV++ Studio panes. */
export const studioCrossProbe = createCrossProbeStore({
  defaultPerspective: "explore",
  defaultUnit: "ns",
});

/** Map SV++ FocusMode onto the 3 canonical Silicon Slate perspectives. */
export function focusModeToPerspective(mode: FocusMode): PerspectiveId {
  if (mode === "signoff") return "signoff";
  if (mode === "whatif") return "root-cause";
  return "explore";
}

/** React selector hook subscribed to {@link studioCrossProbe}. */
export function useStudioCrossProbe<T>(selector: (s: WorkbenchCrossProbeState) => T): T {
  return useStore(studioCrossProbe, selector);
}

/** Echo a reproducible Tcl command into the Silicon Slate Bottom Strip transcript. */
export function echoStudioTcl(command: string, origin: CrossProbeEvent["origin"] = "console"): void {
  const trimmed = command.trim();
  if (!trimmed) return;
  studioCrossProbe.getState().dispatch({ type: "tcl.echoed", origin, command: trimmed });
}

/** Append a driver or load trace hop into the Bottom Strip `Trace` history table. */
export function recordStudioTraceHop(hop: Omit<TraceHop, "id">): void {
  const prev = studioCrossProbe.getState().traceHops;
  const entry: TraceHop = {
    ...hop,
    id: `hop-${Date.now()}-${prev.length + 1}`,
  };
  studioCrossProbe.getState().setTraceHops([...prev.slice(-49), entry]);
}

/** Sync cursor coordinates from Studio viewport into the shared cross-probe bus. */
export function syncStudioCursor(c1: number | null, c2: number | null): void {
  if (c1 === null) return;
  const cur = studioCrossProbe.getState().cursor;
  if (cur.c1 === c1 && cur.c2 === c2) return;
  studioCrossProbe.getState().dispatch({ type: "cursor.moved", origin: "wave", c1, c2 });
}

/** Sync RTL source line focus into the shared cross-probe bus. */
export function syncStudioSourceFocus(file: string | null, line: number): void {
  if (!file) return;
  const cur = studioCrossProbe.getState().activeSource;
  if (cur?.file === file && cur?.line === line) return;
  studioCrossProbe.getState().dispatch({ type: "source.lineFocused", origin: "source", file, line });
}

/** Sync selected signal into the shared cross-probe bus. */
export function syncStudioSignalSelection(signal: string | null, file?: string | null, line?: number): void {
  if (!signal) return;
  if (studioCrossProbe.getState().selectedSignal === signal) return;
  studioCrossProbe.getState().dispatch({
    type: "signal.selected",
    origin: "hierarchy",
    signal,
    file: file ?? undefined,
    line,
  });
}

/** Reset bridge state between unit tests. */
export function resetStudioCrossProbe(): void {
  studioCrossProbe.setState({
    seq: 0,
    lastOrigin: null,
    perspective: "explore",
    cursor: { c1: null, c2: null, freezeAt: null, unit: "ns" },
    selectedScope: null,
    selectedSignal: null,
    selectedProperty: null,
    activeSource: null,
    coneTarget: null,
    traceHops: [],
    traceHistoryIndex: -1,
    lastTclEcho: "",
    tclHistory: [],
  });
}
