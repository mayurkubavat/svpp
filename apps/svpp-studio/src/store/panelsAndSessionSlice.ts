// Verification panels, live force/deposit/breakpoints, hot-reload, active-loads,
// rewind, UVM/RAL, patch verification, and `.gtkw` / `.svpp-session` import-export slice.

import { backend, isTauriRuntime } from "../backend";
import { echoStudioTcl, recordStudioTraceHop, studioCrossProbe } from "./crossProbeBridge";
import type { ForceActionResponse } from "../types";
import { downloadBlobFile } from "../utils/download";
import {
  normalizeWcpColor,
  parseGtkw,
  parseSvppSession,
  serializeGtkw,
  serializeSvppSession,
} from "../waveform/gtkw";
import { normalizeMarkers } from "../waveform/markers";
import { resolveTimescale, snapToTimescale } from "../waveform/timescale";
import { applyThemeAttr, type StoreGet, type StoreSet, type StudioStore } from "./storeTypes";

type PanelsAndSessionKeys =
  | "refreshCoverage"
  | "refreshPower"
  | "refreshAssertions"
  | "inspectFailure"
  | "refreshDiagnostics"
  | "refreshBreakpoints"
  | "refreshPanels"
  | "forceSignal"
  | "depositSignal"
  | "releaseSignal"
  | "addBreakpoint"
  | "toggleBreakpoint"
  | "deleteBreakpoint"
  | "toggleLineBreakpoint"
  | "handleWcpSignalColor"
  | "runTraceLoads"
  | "setShowSvaOverlay"
  | "setShowUpfOverlay"
  | "setShowDiffOverlay"
  | "setMarchingMode"
  | "refreshDiffOverlay"
  | "clearDiffOverlay"
  | "rewindToTime"
  | "refreshUvm"
  | "verifyRtlPatch"
  | "exportGtkw"
  | "importGtkw"
  | "serializeSvppSession"
  | "exportSession"
  | "importSession";

/**
 * Creates the verification-panels, live debug controls, rewind, UVM, patch
 * verification, and `.gtkw`/`.svpp-session` interchange slice for {@link useStudioStore}.
 *
 * @param set - Zustand state setter.
 * @param get - Zustand state getter.
 * @returns Slice actions merged into `StudioStore`.
 */
export function createPanelsAndSessionSlice(
  set: StoreSet,
  get: StoreGet,
): Pick<StudioStore, PanelsAndSessionKeys> {
  let assertionRequest = 0;
  let inspectionRequest = 0;
  async function applySignalAction(kind: ForceActionResponse["kind"], path: string, value?: string) {
    const { workspace, runGeneration, simBusy } = get();
    if (simBusy) {
      set({ statusMessage: null, errorMessage: "Wait for the current simulation command to finish." });
      return;
    }
    if (!workspace?.sim_control.available) {
      set({ statusMessage: null, errorMessage: "Signal changes require a live simulator." });
      return;
    }
    try {
      const res = kind === "release" ? await backend.releaseSignal(path)
        : kind === "force" ? await backend.forceSignal(path, value ?? "")
        : await backend.depositSignal(path, value ?? "");
      if (get().runGeneration !== runGeneration) return;
      if (res?.ok !== true || res.kind !== kind || res.path !== path ||
          !Array.isArray(res.active_forces) || !Number.isFinite(res.sim_time)) {
        throw new Error(`The simulator did not confirm ${kind} for ${path}.`);
      }
      const verb = kind === "force" ? "Forced" : kind === "deposit" ? "Deposited" : "Released";
      echoStudioTcl(
        kind === "release" ? `release ${path}` : `${kind} ${path} ${value ?? ""}`.trim(),
        "drawer",
      );
      set({
        activeForces: res.active_forces,
        statusMessage: `${verb} ${path}${value == null ? "" : " = " + value} @ t=${res.sim_time}`,
        errorMessage: null,
      });
      await get().refreshAll();
    } catch (e) {
      if (get().runGeneration === runGeneration) set({ statusMessage: null, errorMessage: String(e) });
    }
  }

  return {
    async refreshCoverage() {
      const run = get().runGeneration;
      try {
        const coverageReport = await backend.getCoverage();
        if (run !== get().runGeneration) return;
        if (isTauriRuntime() && !coverageReport.source) {
          set({ coverageReport: null, errorMessage: "Coverage source unavailable. Update the SV++ host." });
          return;
        }
        set({ coverageReport });
      } catch (e) {
        if (run === get().runGeneration) set({ coverageReport: null, errorMessage: String(e) });
      }
    },

    async refreshPower() {
      const run = get().runGeneration;
      try {
        const powerReport = await backend.getPower();
        if (run !== get().runGeneration) return;
        // Legacy hosts synthesized telemetry without an availability flag.
        if (isTauriRuntime() && powerReport.available == null) {
          set({ powerReport: { ...powerReport, available: false } });
          return;
        }
        set({ powerReport });
      } catch (e) {
        if (run === get().runGeneration) set({ powerReport: null, errorMessage: String(e) });
      }
    },

    async refreshAssertions() {
      const request = ++assertionRequest;
      const run = get().runGeneration;
      const current = () => request === assertionRequest && run === get().runGeneration;
      try {
        const assertionsReport = await backend.getAssertions();
        if (current()) set({ assertionsReport });
      } catch (e) {
        if (current()) set({ assertionsReport: null, errorMessage: String(e) });
      }
    },

    async inspectFailure(selected) {
      const run = get().runGeneration;
      const request = ++inspectionRequest;
      const current = () => request === inspectionRequest && run === get().runGeneration;
      if (!get().assertionsReport) await get().refreshAssertions();
      const { workspace, assertionsReport } = get();
      if (!current() || !workspace || !assertionsReport) return;
      // A selected row is tied to its report. Labels alone are not stable across runs.
      if (selected && !assertionsReport.items.includes(selected)) return;
      const failures = selected ? [selected] : assertionsReport.items;
      let first: { tick: number; item: (typeof failures)[number] } | undefined;
      for (const item of failures) {
        const tick = item.first_fail_time;
        if (item.fail_count <= 0 || tick == null || !Number.isSafeInteger(tick) ||
            tick < 0 || tick > workspace.end_time) continue;
        if (!first || tick < first.tick) first = { tick, item };
      }
      if (!first) {
        set({ statusMessage: assertionsReport.failed
          ? "No failure time recorded for this run."
          : "No assertion failures recorded for this run." });
        return;
      }
      const { tick, item } = first;
      const vp = workspace.ui_state.viewport;
      const end = Math.max(20, workspace.end_time);
      const span = Math.min(end, Math.max(20, vp.t_end - vp.t_start));
      const start = Math.min(end - span, Math.max(0, tick - Math.floor(span / 4)));
      get().openDockPanel("waveform");
      await get().focusTime(start, start + span, tick, vp.cursor_secondary);
      const ws = get().workspace;
      if (!current() || !ws || get().errorMessage ||
          ws.ui_state.viewport.cursor_primary !== tick) return;
      const detail = `${item.label} · C1 = ${tick} ${ws.time_unit_label ?? "ticks"}`;
      const message = item.message ? ` · ${item.message}` : "";
      // The host may return the first cached file for unknown paths. Only request
      // the exact source key from this workspace. Preserve colons in Windows paths.
      const loc = item.loc?.match(/^(.+):([1-9]\d*)$/);
      const file = loc?.[1];
      const line = Number(loc?.[2]);
      if (!file || !ws.source_files.includes(file) || !Number.isSafeInteger(line)) {
        set({ statusMessage: `${detail} · Source unavailable${message}` });
        return;
      }
      try {
        const source = await backend.getSourceFile(file);
        if (!current() || get().workspace?.ui_state.viewport.cursor_primary !== tick) return;
        if (source.path !== file || !source.text || line > source.text.split("\n").length) {
          set({ statusMessage: `${detail} · Source unavailable${message}` });
          return;
        }
        set({
          sourcePath: file, sourceLine: line, sourceText: source.text, lastCodeTrace: null,
          activeDockPanel: "source", statusMessage: `${detail} · ${item.loc}${message}`,
        });
      } catch (e) {
        if (current()) set({ errorMessage: `${detail} · Source unavailable (${String(e)})` });
      }
    },

    async refreshDiagnostics() {
      try {
        const diagnosticsReport = await backend.getDiagnostics();
        set({ diagnosticsReport });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async refreshBreakpoints() {
      try {
        const res = await backend.listBreakpoints();
        set({ breakpoints: res.breakpoints });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async refreshPanels() {
      await Promise.all([
        get().refreshCoverage(),
        get().refreshPower(),
        get().refreshAssertions(),
        ...(get().activeDockPanel === "uvm" ? [get().refreshUvm()] : []),
        get().refreshDiagnostics(),
        get().refreshBreakpoints(),
      ]);
    },

    forceSignal: (path, value) => applySignalAction("force", path, value),
    depositSignal: (path, value) => applySignalAction("deposit", path, value),
    releaseSignal: (path) => applySignalAction("release", path),

    async addBreakpoint(bp) {
      try {
        const res = await backend.addBreakpoint(bp);
        set({ breakpoints: res.breakpoints, statusMessage: `Added ${bp.kind} breakpoint` });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async toggleBreakpoint(id) {
      try {
        const res = await backend.toggleBreakpoint(id);
        set({ breakpoints: res.breakpoints });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async deleteBreakpoint(id) {
      try {
        const res = await backend.deleteBreakpoint(id);
        set({ breakpoints: res.breakpoints, statusMessage: `Removed breakpoint #${id}` });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async toggleLineBreakpoint(file, line) {
      const existing = get().breakpoints.find(
        (b) => b.kind === "line" && b.line === line && (!b.file || b.file === file),
      );
      if (existing) {
        await get().deleteBreakpoint(existing.id);
      } else {
        await get().addBreakpoint({ kind: "line", file, line });
      }
    },

    handleWcpSignalColor(ev) {
      const color = normalizeWcpColor(ev.color);
      get().setSignalConfig(ev.signal, { color });
      set({ statusMessage: `WCP colored ${ev.signal} → ${color}` });
    },

    async runTraceLoads(signal, time) {
      const { workspace: ws, runGeneration } = get();
      const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
      echoStudioTcl(`loads ${signal} -time ${t}`, "cone");
      studioCrossProbe.getState().dispatch({
        type: "trace.loadRequested",
        origin: "cone",
        signal,
        atCursor: t,
      });
      recordStudioTraceHop({
        direction: "load",
        signal,
        atCursor: t,
        file: get().sourcePath ?? ws?.source_files[0] ?? "rtl",
        line: get().sourceLine || 1,
        scope: signal.includes(".") ? signal.slice(0, signal.lastIndexOf(".")) : "top",
        active: true,
      });
      try {
        const res = await backend.traceActiveLoads(signal, t);
        if (get().runGeneration !== runGeneration) return null;
        const mappedHits = res.loads.map((l) => {
          const colon = l.source_loc.lastIndexOf(":");
          const lf = colon > 0 ? l.source_loc.slice(0, colon) : "";
          const ln = colon > 0 ? Number.parseInt(l.source_loc.slice(colon + 1), 10) || 1 : 1;
          return {
            kind: "load",
            signal,
            target_signal: l.signal,
            process_kind: l.process_kind,
            file: lf,
            line: ln,
            snippet: `${l.signal} (${l.process_kind})`,
            value: l.value,
            last_change_time: l.last_change_time,
            has_x: l.has_x,
            has_z: l.has_z,
          };
        });
        set({
          selectedSignal: signal,
          lastActiveLoads: res,
          lastCodeTrace: {
            schema: "svpp.code_trace/1",
            action: "loads",
            symbol: signal,
            resolved_signal: signal,
            value_at_time: res.source_value,
            query_time: res.query_time,
            count: mappedHits.length,
            declaration: null,
            hits: mappedHits,
          },
          activeDockPanel: "source",
          statusMessage:
            res.count > 0
              ? `Active loads of ${signal} @ t=${t}: ${res.count} (${res.loads.map((l) => l.signal.split(".").pop()).join(", ")})`
              : `No active downstream loads for ${signal} @ t=${t}`,
          errorMessage: null,
        });
        const firstLoc = res.loads.find((l) => l.source_loc && l.source_loc.includes(":"))?.source_loc;
        if (firstLoc) {
          const colon = firstLoc.lastIndexOf(":");
          const file = firstLoc.slice(0, colon);
          const line = Number.parseInt(firstLoc.slice(colon + 1), 10);
          if (file && Number.isFinite(line) && line > 0) {
            await get().focusSource(file, line);
          }
        }
        return res;
      } catch (e) {
        if (get().runGeneration === runGeneration) set({ errorMessage: String(e) });
        return null;
      }
    },

    setShowSvaOverlay(showSvaOverlay) {
      set({ showSvaOverlay });
    },

    setShowUpfOverlay(showUpfOverlay) {
      set({ showUpfOverlay });
    },

    setShowDiffOverlay(showDiffOverlay) {
      set({ showDiffOverlay });
    },

    setMarchingMode(marchingMode) {
      set({
        marchingMode,
        statusMessage: marchingMode
          ? "Marching Mode enabled (waveform tracks live simulation edge)"
          : "Marching Mode paused",
      });
    },

    async refreshDiffOverlay() {
      try {
        const ov = await backend.getDiffOverlay();
        set({ diffOverlay: ov });
      } catch {
        // keep previous diff overlay
      }
    },

    async clearDiffOverlay() {
      try {
        const ov = await backend.clearDiffOverlay();
        set({ diffOverlay: ov, statusMessage: "Cleared svDiff overlay" });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async rewindToTime(time) {
      get().beginRun();
      const run = get().runGeneration;
      echoStudioTcl(`rewind ${time}`, "console");
      set({ simBusy: true, statusMessage: null, errorMessage: null });
      try {
        const res = await backend.simRewind(time);
        if (run !== get().runGeneration) return null;
        const [workspace, waveform] = await Promise.all([
          backend.getWorkspaceSummary(), backend.getWaveformWindow(),
        ]);
        if (run !== get().runGeneration) return null;
        set({
          simBusy: false, workspace, waveform, activeForces: workspace.sim_control.active_forces ?? [],
          lastCodeTrace: null, lastActiveLoads: null,
          diffOverlay: null, whatIfResult: null,
          statusMessage: res.used_snapshot
            ? `Rewound to t=${res.current_time} from checkpoint ${res.restored_checkpoint_time}`
            : `Replayed from time zero to t=${res.current_time}`,
        });
        await get().refreshPanels();
        return res;
      } catch (e) {
        if (run === get().runGeneration) set({ simBusy: false, errorMessage: String(e) });
        return null;
      }
    },

    async refreshUvm() {
      const run = get().runGeneration;
      try {
        const uvmReport = await backend.getUvmReport();
        if (run !== get().runGeneration) return;
        // Legacy hosts synthesized telemetry without an availability flag.
        if (isTauriRuntime() && uvmReport.available == null) {
          set({ uvmReport: { ...uvmReport, available: false } });
          return;
        }
        set({ uvmReport });
      } catch (e) {
        if (run === get().runGeneration) set({ uvmReport: null, errorMessage: String(e) });
      }
    },

    async verifyRtlPatch(path, source, messageId) {
      try {
        const receipt = await backend.verifyRtlPatch(path, source);
        set((s) => ({
          lastVerifyReceipt: receipt,
          statusMessage: receipt.schema === "svpp.verify_patch/2"
            ? receipt.summary
            : "Legacy snippet result. Rerun the original test.",
          errorMessage: null,
          copilotMessages: messageId
            ? s.copilotMessages.map((m) =>
                m.id === messageId ? { ...m, verifyReceipt: receipt } : m,
              )
            : s.copilotMessages,
        }));
        return receipt;
      } catch (e) {
        set({ errorMessage: String(e) });
        return null;
      }
    },

    exportGtkw(download = true) {
      const s = get();
      const gtkw = serializeGtkw({
        signals: [...(s.workspace?.ui_state.watched_signals ?? [])],
        groups: s.traceGroups,
        signalConfigs: s.traceSignalConfigs,
        markers: s.waveMarkers,
        viewport: s.workspace?.ui_state.viewport,
        radix: s.radix,
        dumpfile: s.workspace?.source_path ?? null,
      });
      if (download && isTauriRuntime()) {
        void backend
          .saveTextFile({
            title: "Export Waveform Layout (.gtkw)",
            defaultName: "waveform.gtkw",
            extensions: ["gtkw"],
            content: gtkw,
          })
          .then((res) => {
            if (res.saved) {
              set({
                statusMessage: `Exported .gtkw (${s.workspace?.ui_state.watched_signals.length ?? 0} signals)`,
              });
            }
          })
          .catch((e) => set({ errorMessage: String(e) }));
        return gtkw;
      }
      if (download) {
        downloadBlobFile(gtkw, "waveform.gtkw", "text/plain");
      }
      set({
        statusMessage: `Exported .gtkw (${s.workspace?.ui_state.watched_signals.length ?? 0} signals)`,
      });
      return gtkw;
    },

    async importGtkw(gtkwText) {
      try {
        const parsed = parseGtkw(gtkwText);
        if (parsed.signals.length === 0) {
          throw new Error("No signals found in .gtkw file");
        }
        await backend.applyUiCommand({ action: "set_watched_signals", signals: parsed.signals });
        const ts = resolveTimescale(get().waveform, get().workspace);
        const endMax = Math.max(20, get().workspace?.end_time ?? get().waveform?.end_time ?? 100);
        if (parsed.viewport) {
          await backend.applyUiCommand({
            action: "focus_time",
            t_start: snapToTimescale(parsed.viewport.t_start, ts.time_precision_step, 0, endMax),
            t_end: snapToTimescale(parsed.viewport.t_end, ts.time_precision_step, 0, endMax),
            cursor_primary:
              parsed.viewport.cursor_primary !== null
                ? snapToTimescale(parsed.viewport.cursor_primary, ts.time_precision_step, 0, endMax)
                : null,
            cursor_secondary:
              parsed.viewport.cursor_secondary !== null
                ? snapToTimescale(parsed.viewport.cursor_secondary, ts.time_precision_step, 0, endMax)
                : null,
          });
        }
        const restoredMarkers = normalizeMarkers(parsed.markers, ts.time_precision_step, endMax);
        set({
          traceGroups: parsed.groups,
          traceSignalConfigs: parsed.signalConfigs,
          waveMarkers: restoredMarkers,
          statusMessage: `Imported .gtkw (${parsed.signals.length} signals, ${parsed.groups.length} groups, ${restoredMarkers.length} markers)`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    serializeSvppSession() {
      const s = get();
      const vp = s.workspace?.ui_state.viewport;
      return {
        schema: "svpp.session/1",
        version: 1,
        source_path: s.workspace?.source_path ?? null,
        demo_key: s.workspace?.demo_key ?? null,
        signals: [...(s.workspace?.ui_state.watched_signals ?? [])],
        groups: structuredClone(s.traceGroups),
        signalConfigs: structuredClone(s.traceSignalConfigs),
        expandedBuses: [...s.expandedBuses],
        markers: structuredClone(s.waveMarkers),
        radix: s.radix,
        viewport: vp ? { ...vp } : undefined,
        theme: s.theme,
        layoutPreset: s.layoutPreset,
        showSvaOverlay: s.showSvaOverlay,
        showUpfOverlay: s.showUpfOverlay,
      };
    },

    exportSession(download = true) {
      const session = get().serializeSvppSession();
      const json = serializeSvppSession(session);
      if (download && isTauriRuntime()) {
        void backend
          .saveTextFile({
            title: "Export SV++ Session",
            defaultName: "debug.svpp-session",
            extensions: ["svpp-session", "json"],
            content: json,
          })
          .then((res) => {
            if (res.saved) {
              set({
                statusMessage: `Exported canonical .svpp-session (${session.signals.length} signals, ${session.markers.length} markers)`,
              });
            }
          })
          .catch((e) => set({ errorMessage: String(e) }));
        return json;
      }
      if (download) {
        downloadBlobFile(json, "debug.svpp-session", "application/json");
      }
      set({
        statusMessage: `Exported canonical .svpp-session (${session.signals.length} signals, ${session.markers.length} markers)`,
      });
      return json;
    },

    async importSession(jsonText) {
      try {
        const parsed = parseSvppSession(jsonText);
        if (parsed.theme) {
          applyThemeAttr(parsed.theme);
        }
        await backend.applyUiCommand({ action: "set_watched_signals", signals: parsed.signals });
        const ts = resolveTimescale(get().waveform, get().workspace);
        const endMax = Math.max(20, get().workspace?.end_time ?? get().waveform?.end_time ?? 100);
        if (parsed.viewport) {
          await backend.applyUiCommand({
            action: "focus_time",
            t_start: snapToTimescale(parsed.viewport.t_start, ts.time_precision_step, 0, endMax),
            t_end: snapToTimescale(parsed.viewport.t_end, ts.time_precision_step, 0, endMax),
            cursor_primary:
              parsed.viewport.cursor_primary !== null && parsed.viewport.cursor_primary !== undefined
                ? snapToTimescale(parsed.viewport.cursor_primary, ts.time_precision_step, 0, endMax)
                : null,
            cursor_secondary:
              parsed.viewport.cursor_secondary !== null &&
              parsed.viewport.cursor_secondary !== undefined
                ? snapToTimescale(parsed.viewport.cursor_secondary, ts.time_precision_step, 0, endMax)
                : null,
          });
        }
        const restoredMarkers = normalizeMarkers(parsed.markers, ts.time_precision_step, endMax);
        set({
          traceGroups: parsed.groups,
          traceSignalConfigs: parsed.signalConfigs,
          expandedBuses: parsed.expandedBuses,
          waveMarkers: restoredMarkers,
          radix: parsed.radix ?? get().radix,
          theme: parsed.theme ?? get().theme,
          layoutPreset: parsed.layoutPreset ?? get().layoutPreset,
          showSvaOverlay: parsed.showSvaOverlay ?? true,
          showUpfOverlay: parsed.showUpfOverlay ?? true,
          statusMessage: `Imported .svpp-session (${parsed.signals.length} signals, ${restoredMarkers.length} markers)`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },
  };
}
