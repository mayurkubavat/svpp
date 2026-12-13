// Verification panels, live force/deposit/breakpoints, hot-reload, active-loads,
// rewind, UVM/RAL, patch verification, and `.gtkw` / `.svpp-session` import-export slice.

import { backend, isTauriRuntime } from "../backend";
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
  | "reloadWorkspace"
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

export function createPanelsAndSessionSlice(
  set: StoreSet,
  get: StoreGet,
): Pick<StudioStore, PanelsAndSessionKeys> {
  return {
    async refreshCoverage() {
      try {
        const coverageReport = await backend.getCoverage();
        set({ coverageReport });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async refreshPower() {
      try {
        const powerReport = await backend.getPower();
        set({ powerReport });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async refreshAssertions() {
      try {
        const assertionsReport = await backend.getAssertions();
        set({ assertionsReport });
      } catch (e) {
        set({ errorMessage: String(e) });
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
        get().refreshDiagnostics(),
        get().refreshBreakpoints(),
      ]);
    },

    async forceSignal(path, value) {
      try {
        const res = await backend.forceSignal(path, value);
        set({
          activeForces: res.active_forces,
          statusMessage: `Forced ${path} = ${value} @ t=${res.sim_time}`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async depositSignal(path, value) {
      try {
        const res = await backend.depositSignal(path, value);
        set({
          activeForces: res.active_forces,
          statusMessage: `Deposited ${path} = ${value} @ t=${res.sim_time}`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async releaseSignal(path) {
      try {
        const res = await backend.releaseSignal(path);
        set({
          activeForces: res.active_forces,
          statusMessage: `Released ${path} @ t=${res.sim_time}`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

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

    async reloadWorkspace() {
      try {
        const ws = await backend.reloadWorkspace();
        const wave = await backend.getWaveformWindow();
        set({
          workspace: ws,
          waveform: wave,
          statusMessage: `Hot-reloaded ${ws.title} (preserved ${ws.ui_state.watched_signals.length} signals & cursors)`,
          errorMessage: null,
        });
        await get().refreshPanels();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async runTraceLoads(signal, time) {
      const ws = get().workspace;
      const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
      try {
        const res = await backend.traceActiveLoads(signal, t);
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
        set({ errorMessage: String(e) });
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
        set({ diffOverlay: ov, statusMessage: "Cleared SimCompare diff overlay" });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async rewindToTime(time) {
      try {
        const res = await backend.simRewind(time);
        set({
          statusMessage: `Rewound simulation to t=${res.current_time} (ckpt=${res.restored_checkpoint_time})`,
          errorMessage: null,
        });
        await get().refreshAll();
        return res;
      } catch (e) {
        set({ errorMessage: String(e) });
        return null;
      }
    },

    async refreshUvm() {
      try {
        const rep = await backend.getUvmReport();
        set({ uvmReport: rep });
      } catch {
        // keep previous UVM report
      }
    },

    async verifyRtlPatch(path, source, messageId) {
      try {
        const receipt = await backend.verifyRtlPatch(path, source);
        set((s) => ({
          lastVerifyReceipt: receipt,
          statusMessage: `sv++ Verify Patch: ${receipt.summary}`,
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
            title: "Export GTKWave Layout",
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
      if (download && typeof window !== "undefined" && typeof Blob !== "undefined") {
        try {
          const blob = new Blob([gtkw], { type: "text/plain" });
          const url = URL.createObjectURL(blob);
          const a = document.createElement("a");
          a.href = url;
          a.download = "waveform.gtkw";
          a.click();
          URL.revokeObjectURL(url);
        } catch {
          // jsdom fallback
        }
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
      if (download && typeof window !== "undefined" && typeof Blob !== "undefined") {
        try {
          const blob = new Blob([json], { type: "application/json" });
          const url = URL.createObjectURL(blob);
          const a = document.createElement("a");
          a.href = url;
          a.download = "debug.svpp-session";
          a.click();
          URL.revokeObjectURL(url);
        } catch {
          // jsdom fallback
        }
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
