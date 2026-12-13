// Waveform groups, per-signal display config, `.svppw` layout persistence,
// markers, WaveDrom-style relations/folds/refClock, zoom history, and signal-source jump slice.

import { backend, isTauriRuntime } from "../backend";
import type {
  SvppwLayout,
  TraceSignalConfig,
  WaveRelation,
  WaveTimeFold,
} from "../types";
import {
  createMarker,
  deleteMarker,
  normalizeMarkers,
  recolorMarker,
  renameMarker,
} from "../waveform/markers";
import { resolveTimescale, snapToTimescale } from "../waveform/timescale";
import type { StoreGet, StoreSet, StudioStore } from "./storeTypes";

type WaveLayoutKeys =
  | "addSignalsToWaveform"
  | "moveWatchedSignalTo"
  | "setSignalConfig"
  | "toggleExpandBus"
  | "createTraceGroup"
  | "renameTraceGroup"
  | "toggleTraceGroup"
  | "deleteTraceGroup"
  | "assignSignalToGroup"
  | "serializeSvppwLayout"
  | "saveSvppwLayout"
  | "loadSvppwLayout"
  | "addWaveMarker"
  | "renameWaveMarker"
  | "recolorWaveMarker"
  | "deleteWaveMarker"
  | "addWaveRelation"
  | "deleteWaveRelation"
  | "clearWaveRelations"
  | "addTimeFold"
  | "removeTimeFold"
  | "clearTimeFolds"
  | "setRefClock"
  | "setShowCausalArrows"
  | "applyWaveDiagramPatch"
  | "setSnapToEdge"
  | "zoomToWindow"
  | "zoomBack"
  | "zoomForward"
  | "whySignalValue"
  | "goToSignalSource";

export function createWaveLayoutSlice(
  set: StoreSet,
  get: StoreGet,
): Pick<StudioStore, WaveLayoutKeys> {
  return {
    async addSignalsToWaveform(paths) {
      const clean = Array.from(new Set(paths.map((p) => p.trim()).filter(Boolean)));
      if (clean.length === 0) return;
      try {
        await backend.applyUiCommand({ action: "add_signals", signals: clean });
        await get().refreshAll();
        set({ statusMessage: `Added ${clean.length} signal${clean.length > 1 ? "s" : ""} to waveform` });
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    async moveWatchedSignalTo(fromPath, toPath) {
      const ws = get().workspace;
      if (!ws || fromPath === toPath) return;
      const list = [...ws.ui_state.watched_signals];
      const fromIdx = list.indexOf(fromPath);
      const toIdx = list.indexOf(toPath);
      if (fromIdx < 0 || toIdx < 0) return;
      list.splice(fromIdx, 1);
      list.splice(toIdx, 0, fromPath);
      try {
        await backend.applyUiCommand({ action: "set_watched_signals", signals: list });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    setSignalConfig(path, partial) {
      set((s) => ({
        traceSignalConfigs: {
          ...s.traceSignalConfigs,
          [path]: {
            ...(s.traceSignalConfigs[path] ?? {}),
            ...partial,
          },
        },
      }));
    },

    toggleExpandBus(path) {
      set((s) => {
        const exists = s.expandedBuses.includes(path);
        return {
          expandedBuses: exists
            ? s.expandedBuses.filter((p) => p !== path)
            : [...s.expandedBuses, path],
        };
      });
    },

    createTraceGroup(name, initialSignal, parentId = null) {
      const trimmed = name.trim() || `Group ${get().traceGroups.length + 1}`;
      const id = `grp-${Date.now()}-${get().traceGroups.length + 1}`;
      set((s) => {
        const validParent =
          parentId && s.traceGroups.some((g) => g.id === parentId) ? parentId : null;
        const nextConfigs = initialSignal
          ? {
              ...s.traceSignalConfigs,
              [initialSignal]: { ...(s.traceSignalConfigs[initialSignal] ?? {}), groupId: id },
            }
          : s.traceSignalConfigs;
        return {
          traceGroups: [
            ...s.traceGroups,
            { id, name: trimmed, collapsed: false, ...(validParent ? { parentId: validParent } : {}) },
          ],
          traceSignalConfigs: nextConfigs,
        };
      });
      return id;
    },

    renameTraceGroup(groupId, name) {
      const trimmed = name.trim();
      if (!trimmed) return;
      set((s) => ({
        traceGroups: s.traceGroups.map((g) => (g.id === groupId ? { ...g, name: trimmed } : g)),
      }));
    },

    toggleTraceGroup(groupId) {
      set((s) => ({
        traceGroups: s.traceGroups.map((g) =>
          g.id === groupId ? { ...g, collapsed: !g.collapsed } : g,
        ),
      }));
    },

    deleteTraceGroup(groupId) {
      set((s) => {
        const removedIds = new Set<string>([groupId]);
        let grew = true;
        while (grew) {
          grew = false;
          for (const g of s.traceGroups) {
            if (g.parentId && removedIds.has(g.parentId) && !removedIds.has(g.id)) {
              removedIds.add(g.id);
              grew = true;
            }
          }
        }
        const nextConfigs: Record<string, TraceSignalConfig> = {};
        for (const [k, v] of Object.entries(s.traceSignalConfigs)) {
          nextConfigs[k] = v.groupId && removedIds.has(v.groupId) ? { ...v, groupId: null } : v;
        }
        return {
          traceGroups: s.traceGroups.filter((g) => !removedIds.has(g.id)),
          traceSignalConfigs: nextConfigs,
        };
      });
    },

    assignSignalToGroup(path, groupId) {
      set((s) => ({
        traceSignalConfigs: {
          ...s.traceSignalConfigs,
          [path]: { ...(s.traceSignalConfigs[path] ?? {}), groupId },
        },
      }));
    },

    serializeSvppwLayout() {
      const s = get();
      const vp = s.workspace?.ui_state.viewport;
      return {
        schema: "svpp.wave_layout/1",
        version: 1,
        signals: [...(s.workspace?.ui_state.watched_signals ?? [])],
        groups: structuredClone(s.traceGroups),
        signalConfigs: structuredClone(s.traceSignalConfigs),
        expandedBuses: [...s.expandedBuses],
        markers: structuredClone(s.waveMarkers),
        relations: structuredClone(s.waveRelations),
        timeFolds: structuredClone(s.waveTimeFolds),
        refClock: s.refClock ? { ...s.refClock } : null,
        showCausalArrows: s.showCausalArrows,
        radix: s.radix,
        viewport: vp ? { ...vp } : undefined,
      };
    },

    saveSvppwLayout() {
      const layout = get().serializeSvppwLayout();
      const json = JSON.stringify(layout, null, 2);
      const markerCnt = layout.markers?.length ?? 0;
      if (isTauriRuntime()) {
        void backend
          .saveLayoutAs({ content: json })
          .then((res) => {
            if (res.saved) {
              set({
                statusMessage: `Saved .svppw layout (${layout.signals.length} signals, ${layout.groups.length} groups, ${markerCnt} markers)`,
              });
            }
          })
          .catch((e) => set({ errorMessage: String(e) }));
        return json;
      }
      if (typeof window !== "undefined" && typeof Blob !== "undefined") {
        try {
          const blob = new Blob([json], { type: "application/json" });
          const url = URL.createObjectURL(blob);
          const a = document.createElement("a");
          a.href = url;
          a.download = "waveform.svppw";
          a.click();
          URL.revokeObjectURL(url);
        } catch {
          // jsdom fallback
        }
      }
      set({
        statusMessage: `Saved .svppw layout (${layout.signals.length} signals, ${layout.groups.length} groups, ${markerCnt} markers)`,
      });
      return json;
    },

    async loadSvppwLayout(jsonText) {
      try {
        const parsed = JSON.parse(jsonText) as Partial<SvppwLayout>;
        if (parsed.schema !== "svpp.wave_layout/1" || !Array.isArray(parsed.signals)) {
          throw new Error("Invalid .svppw layout file (expected schema svpp.wave_layout/1)");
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
              parsed.viewport.cursor_secondary !== null && parsed.viewport.cursor_secondary !== undefined
                ? snapToTimescale(parsed.viewport.cursor_secondary, ts.time_precision_step, 0, endMax)
                : null,
          });
        }
        const restoredMarkers = normalizeMarkers(parsed.markers, ts.time_precision_step, endMax);
        set({
          traceGroups: Array.isArray(parsed.groups) ? parsed.groups : [],
          traceSignalConfigs: parsed.signalConfigs ?? {},
          expandedBuses: Array.isArray(parsed.expandedBuses) ? parsed.expandedBuses : [],
          waveMarkers: restoredMarkers,
          waveRelations: Array.isArray(parsed.relations) ? parsed.relations : [],
          waveTimeFolds: Array.isArray(parsed.timeFolds) ? parsed.timeFolds : [],
          refClock: parsed.refClock !== undefined ? parsed.refClock : null,
          showCausalArrows: parsed.showCausalArrows !== undefined ? parsed.showCausalArrows : true,
          radix: parsed.radix ?? get().radix,
          statusMessage: `Loaded .svppw layout (${parsed.signals.length} signals, ${restoredMarkers.length} markers)`,
          errorMessage: null,
        });
        await get().refreshAll();
      } catch (e) {
        set({ errorMessage: String(e) });
      }
    },

    addWaveMarker(time, label, color) {
      const s = get();
      const ts = resolveTimescale(s.waveform, s.workspace);
      const endMax = Math.max(20, s.workspace?.end_time ?? s.waveform?.end_time ?? 100);
      const { marker, markers } = createMarker(
        s.waveMarkers,
        time,
        ts.time_precision_step,
        0,
        endMax,
        label,
        color,
      );
      set({
        waveMarkers: markers,
        statusMessage: `Added marker ${marker.label} @ ${marker.time}${ts.time_unit_label === "ticks" ? "t" : ts.time_unit_label}`,
      });
      return marker;
    },

    renameWaveMarker(id, label) {
      set((s) => ({ waveMarkers: renameMarker(s.waveMarkers, id, label) }));
    },

    recolorWaveMarker(id, color) {
      set((s) => ({ waveMarkers: recolorMarker(s.waveMarkers, id, color) }));
    },

    deleteWaveMarker(id) {
      set((s) => ({ waveMarkers: deleteMarker(s.waveMarkers, id) }));
    },

    addWaveRelation(rel) {
      const id = rel.id?.trim() || `rel-${Date.now()}-${get().waveRelations.length + 1}`;
      const entry: WaveRelation = {
        id,
        fromSignal: rel.fromSignal,
        fromTime: rel.fromTime,
        toSignal: rel.toSignal,
        toTime: rel.toTime,
        style: rel.style ?? "spline",
        label: rel.label,
        color: rel.color ?? "indigo",
        source: rel.source ?? "manual",
      };
      set((s) => {
        const idx = s.waveRelations.findIndex((r) => r.id === id);
        const next =
          idx >= 0
            ? s.waveRelations.map((r, i) => (i === idx ? entry : r))
            : [...s.waveRelations, entry];
        return {
          waveRelations: next,
          statusMessage: `Added relation ${entry.fromSignal.split(".").pop()}@${entry.fromTime} → ${entry.toSignal.split(".").pop()}@${entry.toTime}`,
        };
      });
      return entry;
    },

    deleteWaveRelation(id) {
      set((s) => ({ waveRelations: s.waveRelations.filter((r) => r.id !== id) }));
    },

    clearWaveRelations() {
      set({ waveRelations: [], statusMessage: "Cleared relation arrows" });
    },

    addTimeFold(tStart, tEnd, label, id) {
      const lo = Math.min(tStart, tEnd);
      const hi = Math.max(tStart, tEnd);
      const foldId = id?.trim() || `fold-${Date.now()}-${get().waveTimeFolds.length + 1}`;
      const entry: WaveTimeFold = { id: foldId, tStart: lo, tEnd: hi, label };
      set((s) => {
        const idx = s.waveTimeFolds.findIndex((f) => f.id === foldId);
        const next =
          idx >= 0
            ? s.waveTimeFolds.map((f, i) => (i === idx ? entry : f))
            : [...s.waveTimeFolds, entry];
        return {
          waveTimeFolds: next,
          statusMessage: `Folded timeline [${lo}..${hi}]`,
        };
      });
      return entry;
    },

    removeTimeFold(id) {
      set((s) => ({ waveTimeFolds: s.waveTimeFolds.filter((f) => f.id !== id) }));
    },

    clearTimeFolds() {
      set({ waveTimeFolds: [], statusMessage: "Unfolded all timeline breaks" });
    },

    setRefClock(cfg) {
      set({
        refClock: cfg,
        statusMessage: cfg
          ? `Reference clock: ${cfg.signal} (${cfg.edge ?? "posedge"})`
          : "Cleared reference clock",
      });
    },

    setShowCausalArrows(showCausalArrows) {
      set({ showCausalArrows });
    },

    async applyWaveDiagramPatch(patch) {
      const op = patch.op ?? "merge";
      if (op === "clear") {
        set({
          waveRelations: [],
          waveTimeFolds: [],
          refClock: null,
          showCausalArrows: true,
          statusMessage: "Cleared svWave diagram overlays",
        });
        return;
      }

      if (Array.isArray(patch.signals) && patch.signals.length > 0) {
        try {
          await backend.applyUiCommand({
            action: op === "replace" ? "set_watched_signals" : "add_signals",
            signals: patch.signals,
          });
        } catch {
          // Best-effort signal watch update.
        }
      }

      if (patch.viewport) {
        await get().focusTime(
          patch.viewport.t_start,
          patch.viewport.t_end,
          patch.viewport.cursor_primary ?? null,
          patch.viewport.cursor_secondary ?? null,
        );
      }

      set((s) => {
        let groups = op === "replace" ? [] : [...s.traceGroups];
        if (Array.isArray(patch.removeGroups) && patch.removeGroups.length > 0) {
          const rem = new Set(patch.removeGroups);
          groups = groups.filter((g) => !rem.has(g.id));
        }
        if (Array.isArray(patch.groups)) {
          for (const g of patch.groups) {
            const idx = groups.findIndex((x) => x.id === g.id);
            if (idx >= 0) groups[idx] = { ...groups[idx], ...g };
            else groups.push({ ...g, collapsed: Boolean(g.collapsed) });
          }
        }

        const signalConfigs: Record<string, TraceSignalConfig> =
          op === "replace" ? {} : { ...s.traceSignalConfigs };
        if (patch.signalConfigs && typeof patch.signalConfigs === "object") {
          for (const [sig, cfg] of Object.entries(patch.signalConfigs)) {
            signalConfigs[sig] = { ...(signalConfigs[sig] ?? {}), ...cfg };
          }
        }

        let relations = op === "replace" ? [] : [...s.waveRelations];
        if (Array.isArray(patch.removeRelations) && patch.removeRelations.length > 0) {
          const rem = new Set(patch.removeRelations);
          relations = relations.filter((r) => !rem.has(r.id));
        }
        if (Array.isArray(patch.relations)) {
          for (const r of patch.relations) {
            const rid = r.id?.trim() || `rel-${relations.length + 1}`;
            const normalized: WaveRelation = {
              ...r,
              id: rid,
              style: r.style ?? "spline",
              source: r.source ?? "mcp",
            };
            const idx = relations.findIndex((x) => x.id === rid);
            if (idx >= 0) relations[idx] = normalized;
            else relations.push(normalized);
          }
        }

        let timeFolds = op === "replace" ? [] : [...s.waveTimeFolds];
        if (Array.isArray(patch.removeTimeFolds) && patch.removeTimeFolds.length > 0) {
          const rem = new Set(patch.removeTimeFolds);
          timeFolds = timeFolds.filter((f) => !rem.has(f.id));
        }
        if (Array.isArray(patch.timeFolds)) {
          for (const f of patch.timeFolds) {
            const fid = f.id?.trim() || `fold-${timeFolds.length + 1}`;
            const normalized: WaveTimeFold = {
              id: fid,
              tStart: Math.min(f.tStart, f.tEnd),
              tEnd: Math.max(f.tStart, f.tEnd),
              label: f.label,
            };
            const idx = timeFolds.findIndex((x) => x.id === fid);
            if (idx >= 0) timeFolds[idx] = normalized;
            else timeFolds.push(normalized);
          }
        }

        let markers = op === "replace" ? [] : [...s.waveMarkers];
        if (Array.isArray(patch.removeMarkers) && patch.removeMarkers.length > 0) {
          const rem = new Set(patch.removeMarkers);
          markers = markers.filter((m) => !rem.has(m.id));
        }
        if (Array.isArray(patch.markers)) {
          for (const m of patch.markers) {
            const idx = markers.findIndex((x) => x.id === m.id);
            if (idx >= 0) markers[idx] = m;
            else markers.push(m);
          }
        }

        const refClock =
          patch.refClock !== undefined ? patch.refClock : op === "replace" ? null : s.refClock;
        const showCausalArrows =
          patch.showCausalArrows !== undefined ? patch.showCausalArrows : s.showCausalArrows;

        return {
          traceGroups: groups,
          traceSignalConfigs: signalConfigs,
          waveRelations: relations,
          waveTimeFolds: timeFolds,
          waveMarkers: markers,
          refClock,
          showCausalArrows,
          radix: patch.radix ?? s.radix,
          statusMessage: `Applied svWave diagram (${relations.length} arrows, ${timeFolds.length} folds${refClock ? `, ref=${refClock.signal.split(".").pop()}` : ""})`,
        };
      });

      if (Array.isArray(patch.signals) && patch.signals.length > 0) {
        await get().refreshAll();
      }
    },

    setSnapToEdge(snapToEdge) {
      set({ snapToEdge });
    },

    async zoomToWindow(tStart, tEnd) {
      const s = get();
      const ws = s.workspace;
      const wave = s.waveform;
      const vp = ws?.ui_state.viewport;
      const ts = resolveTimescale(wave, ws);
      const step = ts.time_precision_step;
      const endMax = Math.max(20, ws?.end_time ?? wave?.end_time ?? 100);
      const prevStart = vp?.t_start ?? wave?.t_start ?? 0;
      const prevEnd = vp?.t_end ?? wave?.t_end ?? endMax;
      const ns = snapToTimescale(Math.min(tStart, tEnd), step, 0, Math.max(0, endMax - step));
      const ne = Math.max(ns + step, snapToTimescale(Math.max(tStart, tEnd), step, ns + step, endMax));

      set((cur) => {
        const base =
          cur.zoomHistory.length === 0
            ? [{ t_start: prevStart, t_end: prevEnd }]
            : cur.zoomHistory.slice(0, cur.zoomHistoryIndex + 1);
        const last = base[base.length - 1];
        const nextHist =
          last && last.t_start === ns && last.t_end === ne
            ? base
            : [...base, { t_start: ns, t_end: ne }].slice(-40);
        return {
          zoomHistory: nextHist,
          zoomHistoryIndex: nextHist.length - 1,
        };
      });

      await get().focusTime(
        ns,
        ne,
        vp?.cursor_primary ?? wave?.cursor_primary ?? null,
        vp?.cursor_secondary ?? wave?.cursor_secondary ?? null,
      );
    },

    async zoomBack() {
      const s = get();
      if (s.zoomHistoryIndex <= 0 || s.zoomHistory.length === 0) return;
      const nextIdx = s.zoomHistoryIndex - 1;
      const target = s.zoomHistory[nextIdx];
      if (!target) return;
      set({ zoomHistoryIndex: nextIdx });
      const vp = s.workspace?.ui_state.viewport;
      await get().focusTime(
        target.t_start,
        target.t_end,
        vp?.cursor_primary ?? s.waveform?.cursor_primary ?? null,
        vp?.cursor_secondary ?? s.waveform?.cursor_secondary ?? null,
      );
    },

    async zoomForward() {
      const s = get();
      if (s.zoomHistoryIndex < 0 || s.zoomHistoryIndex >= s.zoomHistory.length - 1) return;
      const nextIdx = s.zoomHistoryIndex + 1;
      const target = s.zoomHistory[nextIdx];
      if (!target) return;
      set({ zoomHistoryIndex: nextIdx });
      const vp = s.workspace?.ui_state.viewport;
      await get().focusTime(
        target.t_start,
        target.t_end,
        vp?.cursor_primary ?? s.waveform?.cursor_primary ?? null,
        vp?.cursor_secondary ?? s.waveform?.cursor_secondary ?? null,
      );
    },

    async whySignalValue(path) {
      const s = get();
      const c1 = s.workspace?.ui_state.viewport.cursor_primary ?? s.waveform?.cursor_primary ?? s.workspace?.end_time ?? 0;
      const row = s.waveform?.rows.find((r) => r.path === path);
      const valStr = row ? row.value_at_c1 : "current value";
      set({ selectedSignal: path });
      await get().runCone(path, c1);
      set({
        activeDockPanel: "proposals",
        statusMessage: `Analyzing why ${path} = ${valStr} @ t=${c1}`,
      });
      void get().askOllama(`Why does ${path} have value ${valStr} at time ${c1}?`, [path]);
    },

    async goToSignalSource(path) {
      const s = get();
      set({ selectedSignal: path });
      if ((s.workspace?.source_files.length ?? 0) > 0) {
        const res = await get().traceCodeSymbol("declaration", path);
        const decl = res?.declaration ?? res?.hits[0];
        if (decl && decl.file && decl.line > 0) {
          set({ activeDockPanel: "source" });
          await get().focusSource(decl.file, decl.line);
          return;
        }
      }
      const shortName = path.split(".").pop() ?? path;
      const srcText = s.sourceText;
      const srcFile = s.sourcePath ?? s.workspace?.source_files[0] ?? null;
      if (srcFile && srcText) {
        const lines = srcText.split(/\r?\n/);
        const re = new RegExp(`\\b${shortName.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}\\b`);
        const foundIdx = lines.findIndex((ln) => re.test(ln));
        if (foundIdx >= 0) {
          set({ activeDockPanel: "source" });
          await get().focusSource(srcFile, foundIdx + 1);
          return;
        }
      }
      await get().runCone(path);
      const focus = get().workspace?.focused_source;
      if (focus) {
        set({ activeDockPanel: "source" });
        await get().focusSource(focus.file, focus.line);
      }
    },
  };
}
