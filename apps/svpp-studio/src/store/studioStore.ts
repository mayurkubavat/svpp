// Central Zustand workbench store synchronizing `WorkspaceSummary`,
// `WaveformWindowPayload`, CodeMirror source text, Dockview layout presets,
// HITL decisions, intent-aware streaming Ollama copilot messages, Ollama health,
// and live `/ui/events` SSE pushes (with graceful polling fallback).

import { create } from "zustand";
import { backend, isNativeInProcessBridge, isTauriRuntime } from "../backend";
import { getThemeById, nextThemeId } from "../themes";
import { echoStudioTcl, recordStudioTraceHop, studioCrossProbe } from "./crossProbeBridge";
import { resolveTimescale, snapToTimescale } from "../waveform/timescale";
import { createPanelsAndSessionSlice } from "./panelsAndSessionSlice";
import {
  applyThemeAttr,
  initialFocusMode,
  initialTheme,
  saveFocusMode,
  type StoreGet,
  type StoreSet,
  type StudioStore,
} from "./storeTypes";
import { createWaveLayoutSlice } from "./waveLayoutSlice";
import type {
  CopilotMessage,
  CopilotToolCallRecord,
  WorkspaceSummary,
  UiState,
} from "../types";

export type { StudioStore };

let aiFallbackPollTimer: ReturnType<typeof setInterval> | null = null;
let aiFallbackPollInFlight = false;
let viewportReqSeq = 0;

/**
 * Stops the active AI job fallback poller and clears its in-flight guard.
 */
export function stopAiFallbackPoller(): void {
  if (aiFallbackPollTimer !== null) {
    clearInterval(aiFallbackPollTimer);
    aiFallbackPollTimer = null;
  }
  aiFallbackPollInFlight = false;
}

/**
 * Starts a deduplicated interval poller for the active native AI job with a
 * re-entrancy guard so overlapping async `getOllamaJob` calls never pile up.
 *
 * @param get - Zustand store getter.
 * @param intervalMs - Poll period in milliseconds.
 */
export function startAiFallbackPoller(get: StoreGet, intervalMs = 600): void {
  stopAiFallbackPoller();
  aiFallbackPollTimer = setInterval(() => {
    const curId = get().activeAiJobId;
    if (!curId) {
      stopAiFallbackPoller();
      return;
    }
    if (aiFallbackPollInFlight) {
      return;
    }
    aiFallbackPollInFlight = true;
    void backend
      .getOllamaJob(curId)
      .then(async (latest) => {
        if (latest.job_id === curId && latest.status !== "running") {
          await get().handleOllamaJob(latest);
        }
      })
      .catch(() => {
        // Ignore transient polling errors.
      })
      .finally(() => {
        aiFallbackPollInFlight = false;
      });
  }, intervalMs);
}

// Older hosts only return the force count. Keep the last receipt for the
// same session if the count agrees. A new project must never inherit it.
function currentForces(ws: WorkspaceSummary, previous: StudioStore["activeForces"] = []) {
  const sim = ws.sim_control;
  if (!sim.available) return [];
  return sim.active_forces ?? (sim.forced_count === previous.length ? previous : []);
}

function projectFocus(ws: WorkspaceSummary) {
  if (ws.focused_source && ws.source_files.includes(ws.focused_source.file)) return ws.focused_source;
  return ws.source_files[0] ? { file: ws.source_files[0], line: 1 } : null;
}

const clearedSource = {
  sourcePath: null, sourceLine: 1, sourceText: "", sourceOutline: null,
  lastCodeTrace: null, lastActiveLoads: null,
};

async function loadProject(
  set: StoreSet, get: StoreGet, load: () => Promise<WorkspaceSummary>, reload = false,
) {
  get().beginRun();
  const { runGeneration, sourcePath, sourceLine } = get();
  set({ simBusy: true, statusMessage: null, errorMessage: null });
  try {
    const ws = await load();
    if (runGeneration !== get().runGeneration) return;
    // Hot reload can change the text of a file without changing its path.
    const focus = reload && sourcePath && ws.source_files.includes(sourcePath)
      ? { file: sourcePath, line: sourceLine } : projectFocus(ws);
    set({
      ...clearedSource, workspace: ws, waveform: null, activeForces: currentForces(ws),
      showWelcome: false, zoomHistory: [], zoomHistoryIndex: -1, diffOverlay: null, whatIfResult: null,
      ...(reload ? {} : { selectedSignal: null }),
    });
    const wave = await backend.getWaveformWindow();
    if (runGeneration !== get().runGeneration) return;
    set({
      waveform: wave, simBusy: false,
      statusMessage: reload
        ? `Hot-reloaded ${ws.title} (${ws.ui_state.watched_signals.length} watched signals)`
        : `Loaded ${ws.title}`,
    });
    await Promise.all([
      get().refreshPanels(), get().refreshSourceOutline(),
      focus && get().focusSource(focus.file, focus.line),
    ]);
  } catch (e) {
    if (runGeneration === get().runGeneration) set({ simBusy: false, statusMessage: null, errorMessage: String(e) });
  }
}

/**
 * Central Zustand store for the SV++ workbench UI.
 *
 * Synchronizes `WorkspaceSummary`, `WaveformWindowPayload`, CodeMirror source
 * state, Dockview layout presets, verification panels, HITL decisions, and
 * optional local `svAgent` threads.
 */
export const useStudioStore = create<StudioStore>((set, get) => ({
  workspace: null,
  waveform: null,
  sourcePath: null,
  sourceText: "",
  sourceLine: 1,
  sourceOutline: null,
  lastCodeTrace: null,
  selectedSignal: null,
  radix: "hex",
  layoutPreset: "debug",
  focusMode: initialFocusMode(),
  theme: initialTheme(),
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
  waveMarkers: [],
  waveRelations: [],
  waveTimeFolds: [],
  refClock: null,
  showCausalArrows: false,
  snapToEdge: true,
  zoomHistory: [],
  lastActiveLoads: null,
  showSvaOverlay: false,
  showUpfOverlay: false,
  showDiffOverlay: true,
  diffOverlay: null,
  marchingMode: false,
  uvmReport: null,
  lastVerifyReceipt: null,
  zoomHistoryIndex: -1,
  coverageReport: null,
  powerReport: null,
  assertionsReport: null,
  runGeneration: 0,
  diagnosticsReport: null,
  activeForces: [],
  breakpoints: [],
  simBusy: false,
  aiLoading: false,
  activeAiJobId: null,
  aiProgressLabel: null,
  ollamaStatus: null,
  sseMode: isTauriRuntime() ? "sse" : "mock",
  copilotMessages: [],
  copilotThreads: [
    {
      id: "thread-1",
      title: "New Chat",
      turn_count: 0,
      compaction_count: 0,
      message_count: 0,
      updated_at_ms: 0,
    },
  ],
  activeThreadId: "thread-1",
  copilotSettings: {
    mode: "agent",
    keep_alive: "60m",
    custom_instructions: "",
    selected_model: null,
  },
  copilotMetrics: null,
  statusMessage: null,
  errorMessage: null,
  activeDockPanel: null,

  async init() {
    applyThemeAttr(get().theme);
    await get().refreshAll();
    void get().refreshPanels();
    // In Mac App Store sandbox builds, defer optional local Ollama checks until
    // the user explicitly toggles svAgent on or clicks the refresh control.
    if (!isNativeInProcessBridge()) {
      void get().checkOllamaStatus(true);
    }
    void get().refreshThreads();
    try {
      const settings = await backend.getCopilotSettings();
      set({ copilotSettings: settings });
    } catch {
      // Non-fatal in preview/legacy mode.
    }
    try {
      const preloadedLayout = await backend.getLoadedLayout();
      if (preloadedLayout) {
        await get().loadSvppwLayout(preloadedLayout);
      }
    } catch {
      // Non-fatal when no companion .svppw layout is attached.
    }
    try {
      const preloadedDiag = await backend.getWaveDiagram();
      if (preloadedDiag) {
        await get().applyWaveDiagramPatch(preloadedDiag);
      }
    } catch {
      // Non-fatal when no diagram patch is active.
    }
  },

  beginRun() {
    ++viewportReqSeq;
    set((s) => ({
      runGeneration: s.runGeneration + 1,
      assertionsReport: null, coverageReport: null, powerReport: null, uvmReport: null,
    }));
  },

  async refreshAll() {
    if (get().simBusy) return;
    const generation = get().runGeneration;
    try {
      const ws = await backend.getWorkspaceSummary();
      const wave = await backend.getWaveformWindow();
      if (generation !== get().runGeneration) return;
      const prev = get().workspace;
      // Also catch project changes initiated by a native menu, MCP or a live update.
      const sameProject = prev && ws.source_path === prev.source_path &&
        ws.demo_key === prev.demo_key && ws.ui_state.session_id === prev.ui_state.session_id;
      const projectChanged = !!prev && (!sameProject || ws.source_revision !== prev.source_revision);
      const { sourcePath, sourceLine } = get();
      const reloadFocus = projectChanged && sameProject && sourcePath && ws.source_files.includes(sourcePath)
        ? { file: sourcePath, line: sourceLine } : null;
      const runChanged = projectChanged || (!!prev && (
        ws.sim_control.time !== prev.sim_control.time ||
        ws.sim_control.delta_count !== prev.sim_control.delta_count ||
        ws.assertions_failed !== prev.assertions_failed));
      if (runChanged) get().beginRun();
      set((s) => ({
        ...(projectChanged && clearedSource),
        activeForces: currentForces(ws, projectChanged ? [] : s.activeForces),
        workspace: ws,
        waveform: wave,
        ollamaStatus: ws.ollama_status?.checked ? ws.ollama_status : s.ollamaStatus,
        errorMessage: null,
      }));
      void get().refreshSourceOutline();
      if (runChanged) void get().refreshPanels();

      // A C1 move may echo over the live bridge. Do not reapply unchanged host
      // focus over a local source selection (for example, an assertion jump).
      if (!runChanged && prev && get().sourcePath &&
          ws.focused_source?.file === prev.focused_source?.file &&
          ws.focused_source?.line === prev.focused_source?.line) return;

      const focus = reloadFocus ?? projectFocus(ws);
      if (focus && (focus.file !== get().sourcePath || !get().sourceText)) {
        await get().focusSource(focus.file, focus.line);
      } else if (focus) {
        set({ sourceLine: focus.line });
      }
    } catch (e) {
      if (generation === get().runGeneration) set({ errorMessage: String(e) });
    }
  },

  async refreshWaveform() {
    const generation = get().runGeneration;
    try {
      const wave = await backend.getWaveformWindow();
      if (generation === get().runGeneration) set({ waveform: wave });
    } catch (e) {
      if (generation === get().runGeneration) set({ errorMessage: String(e) });
    }
  },

  async handleLiveUiState(state: UiState) {
    const cur = get().workspace;
    // The current command already fetches its post-operation summary. An
    // earlier echo could otherwise invalidate the request before it commits.
    if (get().simBusy || (cur && cur.ui_state.revision === state.revision)) return;
    await get().refreshAll();
    if (state.active_panel && state.active_panel !== cur?.ui_state.active_panel) {
      set({ activeDockPanel: state.active_panel });
    }
  },

  handleOllamaStatus(status) {
    set({ ollamaStatus: status });
  },

  handleOllamaChunk(chunk) {
    get().handleCopilotToken({
      job_id: chunk.job_id,
      thread_id: chunk.thread_id ?? get().activeThreadId,
      delta: chunk.delta,
      accumulated_len: chunk.accumulated_len,
    });
  },

  handleCopilotToken(ev) {
    set((s) => {
      let idx = s.copilotMessages.findIndex((m) => m.jobId === ev.job_id);
      if (idx < 0) {
        idx = s.copilotMessages.findIndex((m) => m.streaming);
      }
      if (idx < 0) return s;
      const next = [...s.copilotMessages];
      const cur = next[idx];
      next[idx] = {
        ...cur,
        jobId: cur.jobId ?? ev.job_id,
        detail: cur.detail + ev.delta,
        streaming: true,
      };
      return {
        copilotMessages: next,
        aiProgressLabel: `Streaming… (${ev.accumulated_len} chars)`,
      };
    });
  },

  handleCopilotToolStart(ev) {
    set((s) => {
      let idx = s.copilotMessages.findIndex((m) => m.jobId === ev.job_id);
      if (idx < 0) {
        idx = s.copilotMessages.findIndex((m) => m.streaming);
      }
      const next = [...s.copilotMessages];
      const rec: CopilotToolCallRecord = {
        call_id: ev.call_id,
        tool: ev.tool,
        arguments_json: ev.arguments_json,
        status: "running",
        ok: true,
        summary: "Running…",
        output_json: "",
      };
      if (idx >= 0) {
        const cur = next[idx];
        const existing = cur.toolCalls ?? [];
        const updatedTools = existing.some((t) => t.call_id === ev.call_id)
          ? existing.map((t) => (t.call_id === ev.call_id ? rec : t))
          : [...existing, rec];
        next[idx] = { ...cur, jobId: cur.jobId ?? ev.job_id, toolCalls: updatedTools, streaming: true };
      } else {
        next.push({
          id: `job-${ev.job_id}`,
          jobId: ev.job_id,
          threadId: ev.thread_id,
          role: "assistant",
          headline: "Copilot",
          detail: "",
          streaming: true,
          citations: [],
          toolCalls: [rec],
        });
      }
      return {
        copilotMessages: next,
        aiProgressLabel: `Running ${ev.tool}…`,
      };
    });
  },

  handleCopilotToolDone(ev) {
    set((s) => {
      let idx = s.copilotMessages.findIndex((m) => m.jobId === ev.job_id);
      if (idx < 0) {
        idx = s.copilotMessages.findIndex((m) => m.streaming);
      }
      if (idx < 0) return s;
      const next = [...s.copilotMessages];
      const cur = next[idx];
      const existing = cur.toolCalls ?? [];
      const doneRec: CopilotToolCallRecord = {
        call_id: ev.call_id,
        tool: ev.tool,
        arguments_json: existing.find((t) => t.call_id === ev.call_id)?.arguments_json ?? "{}",
        status: ev.ok ? "done" : "error",
        ok: ev.ok,
        summary: ev.summary,
        output_json: ev.output_json,
        evidence_json: ev.evidence_json,
        proposed_decision: ev.proposed_decision,
      };
      const updatedTools = existing.some((t) => t.call_id === ev.call_id)
        ? existing.map((t) => (t.call_id === ev.call_id ? doneRec : t))
        : [...existing, doneRec];
      const mergedCits = [...cur.citations];
      for (const c of ev.citations ?? []) {
        if (!mergedCits.includes(c)) mergedCits.push(c);
      }
      next[idx] = {
        ...cur,
        toolCalls: updatedTools,
        citations: mergedCits,
        usedEvidence: cur.usedEvidence || Boolean(ev.evidence_json),
      };
      return {
        copilotMessages: next,
        aiProgressLabel: `Completed ${ev.tool}`,
      };
    });
  },

  handleCopilotError(ev) {
    set((s) => {
      const idx = s.copilotMessages.findIndex((m) => m.jobId === ev.job_id || m.streaming);
      if (idx < 0) {
        return { errorMessage: ev.error };
      }
      const next = [...s.copilotMessages];
      const cur = next[idx];
      next[idx] = {
        ...cur,
        streaming: false,
        detail: cur.detail || ev.error,
      };
      return { copilotMessages: next, errorMessage: ev.error };
    });
  },

  async handleCopilotDone(job) {
    await get().handleOllamaJob(job);
  },

  async handleOllamaJob(job) {
    const terminal = job.status === "completed" || job.status === "cancelled" || job.status === "error";
    if (terminal) {
      stopAiFallbackPoller();
    }
    set((s) => {
      // Guarantee at most ONE live assistant turn: match by jobId OR active streaming slot.
      let idx = s.copilotMessages.findIndex((m) => m.jobId === job.job_id);
      if (idx < 0) {
        idx = s.copilotMessages.findIndex((m) => m.streaming);
      }
      const nextMsgs = [...s.copilotMessages];
      const prev = idx >= 0 ? nextMsgs[idx] : undefined;
      const incomingTools: CopilotToolCallRecord[] | undefined = job.tool_calls?.map((t) => ({
        ...t,
        status: t.ok ? "done" : "error",
      }));
      const mergedTools =
        incomingTools && incomingTools.length > 0 ? incomingTools : prev?.toolCalls;

      const msg: CopilotMessage = {
        id: prev ? prev.id : `job-${job.job_id}`,
        jobId: job.job_id,
        threadId: job.thread_id ?? prev?.threadId ?? s.activeThreadId,
        role: job.status === "error" ? "error" : "assistant",
        headline: job.headline || (job.used_evidence ? "Copilot" : "Copilot"),
        detail: terminal ? job.detail : (job.partial_text || (prev ? prev.detail : "")),
        model: job.model || prev?.model || undefined,
        intent: job.intent,
        usedEvidence: job.used_evidence,
        streaming: job.status === "running",
        cancelled: job.cancelled,
        toolsFallbackUsed: job.tools_fallback_used ?? prev?.toolsFallbackUsed,
        citations: job.citations && job.citations.length > 0 ? job.citations : (prev?.citations ?? []),
        toolCalls: mergedTools,
        metrics: job.metrics ?? prev?.metrics,
      };
      if (idx >= 0) {
        nextMsgs[idx] = msg;
      } else if (job.job_id) {
        nextMsgs.push(msg);
      }

      // Clean up any other stale streaming flag so zero orphaned "Thinking..." bubbles exist.
      const cleanedMsgs = nextMsgs.map((m, i) =>
        terminal && m.streaming && i !== (idx >= 0 ? idx : nextMsgs.length - 1)
          ? { ...m, streaming: false }
          : m,
      );

      const isActive = s.activeAiJobId === job.job_id || s.activeAiJobId === null;
      return {
        copilotMessages: cleanedMsgs,
        copilotMetrics: job.metrics ?? s.copilotMetrics,
        aiLoading: isActive ? !terminal : s.aiLoading,
        activeAiJobId: isActive && terminal ? null : (job.status === "running" ? job.job_id : s.activeAiJobId),
        aiProgressLabel: terminal
          ? null
          : job.used_evidence
            ? "Analyzing svpp.evidence/1…"
            : "Generating reply…",
      };
    });

    if (terminal) {
      void get().refreshThreads();
      if (job.used_evidence) {
        await get().refreshAll();
      }
    }
  },

  setSseMode(sseMode) {
    set({ sseMode });
  },

  loadDemo: (demo) => loadProject(set, get, () => backend.loadDemo(demo)),
  loadFile: (path, maxTime) => loadProject(set, get, () => backend.loadFile(path, maxTime)),
  reloadWorkspace: () => loadProject(set, get, () => backend.reloadWorkspace(), true),

  async pickAndLoadFile(maxTime) {
    try {
      const picked = await backend.pickNativeFile();
      if (picked) await get().loadFile(picked, maxTime);
    } catch (e) {
      set({ statusMessage: null, errorMessage: String(e) });
    }
  },

  async pickAndLoadFolder(maxTime) {
    try {
      const folder = await backend.pickNativeFolder();
      if (folder) await loadProject(set, get, () => backend.openFolder(folder, maxTime));
    } catch (e) {
      set({ statusMessage: null, errorMessage: String(e) });
    }
  },

  async attachSources(path, kind = "folder") {
    if (get().simBusy) return;
    const run = get().runGeneration;
    try {
      // The combined picker RPC also returns the current summary on cancel.
      const picked = path || await (kind === "file" ? backend.pickNativeFile() : backend.pickNativeFolder());
      if (run !== get().runGeneration) return;
      if (!picked) {
        set({ statusMessage: "Source attachment canceled.", errorMessage: null });
        return;
      }
      const ws = await backend.attachSources(picked, kind);
      if (run !== get().runGeneration) return;
      const focus = projectFocus(ws);
      if (!focus) throw new Error("No source files attached.");
      get().beginRun();
      set({
        ...clearedSource, workspace: ws, activeDockPanel: "source", activeForces: currentForces(ws, get().activeForces),
        statusMessage: `Attached ${ws.source_files.length} SystemVerilog source files`,
        errorMessage: null,
      });
      await Promise.all([
        get().refreshSourceOutline(), get().focusSource(focus.file, focus.line), get().refreshPanels(),
      ]);
    } catch (e) {
      if (run === get().runGeneration) set({ statusMessage: null, errorMessage: String(e) });
    }
  },

  async refreshSourceOutline() {
    const run = get().runGeneration;
    try {
      const outline = await backend.getSourceOutline();
      if (run === get().runGeneration) set({ sourceOutline: outline });
    } catch {
      if (run === get().runGeneration) set({ sourceOutline: null });
    }
  },

  async traceCodeSymbol(action, symbol, file, line, time) {
    const { workspace: ws, runGeneration } = get();
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
    try {
      const res = await backend.traceCodeSymbol({
        action,
        symbol,
        file: file ?? get().sourcePath,
        line: line ?? get().sourceLine,
        time: t,
      });
      if (runGeneration !== get().runGeneration) return null;
      set({
        lastCodeTrace: res,
        selectedSignal: res.resolved_signal ?? get().selectedSignal,
        activeDockPanel: "source",
        statusMessage:
          res.count > 0
            ? `${action === "loads" ? "Loads" : action === "declaration" ? "Declaration" : "Drivers"} for ${res.resolved_signal ?? symbol}: ${res.count} hit${res.count === 1 ? "" : "s"} @ t=${t}`
            : `No ${action} hits found for ${symbol} @ t=${t}`,
        errorMessage: null,
      });
      if (action === "drivers") {
        await get().refreshAll();
      }
      if (runGeneration !== get().runGeneration) return null;
      const firstHit = res.hits[0] ?? res.declaration;
      if (firstHit && firstHit.file && firstHit.line > 0) {
        await get().focusSource(firstHit.file, firstHit.line);
      }
      return res;
    } catch (e) {
      if (runGeneration === get().runGeneration) set({ errorMessage: String(e) });
      return null;
    }
  },

  clearCodeTrace() {
    set({ lastCodeTrace: null });
  },

  async focusSource(file, line) {
    const generation = get().runGeneration;
    try {
      const res = await backend.getSourceFile(file);
      if (generation !== get().runGeneration) return;
      set({ sourcePath: res.path, sourceText: res.text, sourceLine: Math.max(1, line) });
    } catch (e) {
      if (generation !== get().runGeneration) return;
      set({
        sourcePath: file,
        sourceText: `// Could not read ${file}: ${String(e)}\n`,
        sourceLine: 1,
      });
    }
  },

  selectSignal(path) {
    set({ selectedSignal: path });
  },

  setRadix(radix) {
    set({ radix });
  },

  setLayoutPreset(layoutPreset) {
    const focusMode =
      layoutPreset === "uvm" || layoutPreset === "signoff" || layoutPreset === "whatif"
        ? layoutPreset
        : "debug";
    saveFocusMode(focusMode);
    set({ layoutPreset, focusMode });
  },

  setFocusMode(focusMode) {
    saveFocusMode(focusMode);
    const nextPreset = focusMode === "debug" ? "debug" : focusMode;
    set({
      focusMode,
      layoutPreset: nextPreset,
      activeDockPanel:
        focusMode === "uvm"
          ? "uvm"
          : focusMode === "signoff"
            ? "coverage"
            : focusMode === "whatif"
              ? "breakpoints"
              : "waveform",
    });
    if (focusMode === "uvm") {
      void get().refreshUvm();
    } else if (focusMode === "signoff") {
      void get().refreshCoverage();
      void get().refreshAssertions();
      void get().refreshPower();
      void get().refreshDiagnostics();
    } else if (focusMode === "whatif") {
      void get().refreshBreakpoints();
    }
  },

  toggleTheme() {
    const next = nextThemeId(get().theme);
    applyThemeAttr(next);
    set({ theme: next });
  },

  setTheme(theme) {
    const canonical = getThemeById(theme).id;
    applyThemeAttr(canonical);
    set({ theme: canonical });
  },

  setShowWelcome(showWelcome) {
    set({ showWelcome });
  },

  setPaletteOpen(paletteOpen) {
    set({ paletteOpen });
  },

  setShortcutsOpen(shortcutsOpen) {
    set({ shortcutsOpen });
  },

  setDiffModalOpen(diffModalOpen) {
    set({ diffModalOpen });
  },

  openWhatIf(signal, tab = "whatif") {
    set((s) => ({
      whatIfOpen: true,
      whatIfInitialTab: tab,
      whatIfTargetSignal: signal ?? s.selectedSignal ?? s.whatIfTargetSignal,
    }));
  },

  setWhatIfOpen(whatIfOpen) {
    set({ whatIfOpen });
  },

  openDockPanel(panelKey) {
    set({ showWelcome: false, activeDockPanel: panelKey });
    if (panelKey === "coverage") void get().refreshCoverage();
    else if (panelKey === "power") void get().refreshPower();
    else if (panelKey === "assertions") void get().refreshAssertions();
    else if (panelKey === "diagnostics") void get().refreshDiagnostics();
    else if (panelKey === "breakpoints") void get().refreshBreakpoints();
    else if (panelKey === "uvm" || panelKey === "ral") void get().refreshUvm();
  },

  clearBanner() {
    set({ statusMessage: null, errorMessage: null });
  },

  async simControl(action, ticks) {
    get().beginRun();
    const run = get().runGeneration;
    set({ simBusy: true, errorMessage: null, statusMessage: null });
    const tclCmd =
      action === "run_ticks"
        ? `run ${ticks ?? 50}ns`
        : action === "run_to_end"
          ? "run -all"
          : action === "step_delta"
            ? "step -delta"
            : action === "step_time"
              ? "step"
              : action;
    echoStudioTcl(tclCmd, "console");
    try {
      const ws = await backend.simControl(action, ticks);
      const wave = await backend.getWaveformWindow();
      if (run !== get().runGeneration) return;
      set({
        simBusy: false,
        activeForces: currentForces(ws, action === "reset" ? [] : get().activeForces),
        ...(action === "reset" && {
          lastCodeTrace: null, lastActiveLoads: null, diffOverlay: null, whatIfResult: null,
        }),
        workspace: ws,
        waveform: wave,
        statusMessage: `Sim ${action} → t=${ws.sim_control.time} (Δ=${ws.sim_control.delta_count}, ${ws.sim_control.stop_reason})`,
      });
      void get().refreshAssertions();
      const { activeDockPanel, showUpfOverlay } = get();
      if (activeDockPanel === "coverage") void get().refreshCoverage();
      if (activeDockPanel === "power" || showUpfOverlay) void get().refreshPower();
      if (activeDockPanel === "uvm" || activeDockPanel === "ral") void get().refreshUvm();
    } catch (e) {
      if (run === get().runGeneration) set({ simBusy: false, errorMessage: String(e) });
    }
  },

  async runWhatIf(forces, ticks, atTime) {
    set({ whatIfLoading: true, errorMessage: null });
    try {
      const res = await backend.runWhatIf(forces, ticks, atTime);
      set({
        whatIfLoading: false,
        whatIfResult: res,
        statusMessage: `What-If probe (${res.start_time}→${res.end_time}): ${res.changed_signals.length} changed signals (rolled back)`,
      });
      await get().refreshAll();
    } catch (e) {
      set({ whatIfLoading: false, errorMessage: String(e) });
    }
  },

  async jumpToWhatIfSignal(path, tStart, tEnd) {
    const ws = get().workspace;
    if (ws && !ws.ui_state.watched_signals.includes(path)) {
      await backend.applyUiCommand({ action: "add_signals", signals: [path] });
    }
    set({ selectedSignal: path, activeDockPanel: "waveform" });
    const endMax = Math.max(20, ws?.end_time ?? tEnd);
    const ns = Math.max(0, Math.min(tStart, endMax - 1));
    const ne = Math.max(ns + 1, Math.min(Math.max(tEnd, ns + 20), endMax));
    await get().focusTime(ns, ne, Math.min(tEnd, endMax), ws?.ui_state.viewport.cursor_secondary ?? null);
  },

  async focusTime(tStart, tEnd, c1, c2) {
    const ws = get().workspace;
    const wave = get().waveform;
    const ts = resolveTimescale(wave, ws);
    const step = ts.time_precision_step;
    const endMax = Math.max(20, ws?.end_time ?? wave?.end_time ?? 100);
    const ns = snapToTimescale(tStart, step, 0, Math.max(0, endMax - step));
    const ne = Math.max(ns + step, snapToTimescale(tEnd, step, ns + step, endMax));
    const snappedC1 = c1 !== null ? snapToTimescale(c1, step, 0, endMax) : null;
    const snappedC2 = c2 !== null ? snapToTimescale(c2, step, 0, endMax) : null;
    const seq = ++viewportReqSeq;

    // Optimistic viewport update so rapid wheel/pan/button zoom reads fresh bounds
    // immediately and never snaps backward while an RPC round-trip is in flight.
    set((s) => ({
      workspace: s.workspace
        ? {
            ...s.workspace,
            ui_state: {
              ...s.workspace.ui_state,
              viewport: {
                t_start: ns,
                t_end: ne,
                cursor_primary: snappedC1,
                cursor_secondary: snappedC2,
              },
            },
          }
        : s.workspace,
      waveform: s.waveform
        ? {
            ...s.waveform,
            t_start: ns,
            t_end: ne,
            cursor_primary: snappedC1,
            cursor_secondary: snappedC2,
          }
        : s.waveform,
    }));

    try {
      await backend.applyUiCommand({
        action: "focus_time",
        t_start: ns,
        t_end: ne,
        cursor_primary: snappedC1,
        cursor_secondary: snappedC2,
      });
      if (seq !== viewportReqSeq) return;
      const [nextWs, nextWave] = await Promise.all([
        backend.getWorkspaceSummary(),
        backend.getWaveformWindow(),
      ]);
      if (seq !== viewportReqSeq) return;
      set((s) => ({
        workspace: nextWs,
        waveform: nextWave,
        ollamaStatus: nextWs.ollama_status?.checked ? nextWs.ollama_status : s.ollamaStatus,
        errorMessage: null,
      }));
    } catch (e) {
      if (seq === viewportReqSeq) {
        set({ errorMessage: String(e) });
      }
    }
  },

  async zoomBy(factor, anchorTime) {
    const ws = get().workspace;
    const wave = get().waveform;
    if (!ws) return;
    const vp = ws.ui_state.viewport;
    const ts = resolveTimescale(wave, ws);
    const step = ts.time_precision_step;
    const endMax = Math.max(20, ws.end_time ?? wave?.end_time ?? 100);
    const curStart = vp.t_start;
    const curEnd = Math.max(curStart + step, vp.t_end);
    const span = Math.max(step * 2, curEnd - curStart);
    // Anchor at explicit pointer time (wheel zoom), or at C1 ONLY when C1 lies strictly
    // inside the visible window (never snapping to 0ns or endMax when C1 sits on an edge
    // or outside the currently zoomed region). Otherwise anchor at the visible midpoint.
    const c1 = vp.cursor_primary;
    const c1StrictlyInside = c1 !== null && c1 > curStart && c1 < curEnd;
    const anchor =
      anchorTime !== undefined
        ? Math.max(curStart, Math.min(curEnd, anchorTime))
        : c1StrictlyInside
          ? c1
          : curStart + span / 2;
    const minSpan = Math.max(step * 4, 4);
    const rawSpan = Math.round((span * factor) / step) * step || step;
    const newSpan = Math.max(minSpan, Math.min(endMax, rawSpan));
    const rel = Math.max(0, Math.min(1, (anchor - curStart) / span));
    let ns = anchor - newSpan * rel;
    let ne = ns + newSpan;
    if (ns < 0) {
      ns = 0;
      ne = Math.min(endMax, newSpan);
    }
    if (ne > endMax) {
      ne = endMax;
      ns = Math.max(0, endMax - newSpan);
    }
    const snappedNs = snapToTimescale(ns, step, 0, Math.max(0, endMax - step));
    const snappedNe = Math.max(
      snappedNs + step,
      snapToTimescale(ne, step, snappedNs + step, endMax),
    );
    await get().zoomToWindow(snappedNs, snappedNe);
  },

  async fitAll() {
    const ws = get().workspace;
    if (!ws) return;
    const vp = ws.ui_state.viewport;
    const fullEnd = Math.max(20, ws.end_time);
    if (vp.t_start !== 0 || vp.t_end !== fullEnd) {
      await get().zoomToWindow(0, fullEnd);
      return;
    }
    await get().focusTime(0, fullEnd, vp.cursor_primary, vp.cursor_secondary);
  },

  async toggleWatchSignal(path) {
    const ws = get().workspace;
    if (!ws) return;
    const watched = ws.ui_state.watched_signals.includes(path);
    try {
      await backend.applyUiCommand({
        action: watched ? "remove_signals" : "add_signals",
        signals: [path],
      });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async reorderWatchedSignal(path, delta) {
    const ws = get().workspace;
    if (!ws) return;
    const list = [...ws.ui_state.watched_signals];
    const idx = list.indexOf(path);
    const nextIdx = idx + delta;
    if (idx < 0 || nextIdx < 0 || nextIdx >= list.length) return;
    [list[idx], list[nextIdx]] = [list[nextIdx], list[idx]];
    try {
      await backend.applyUiCommand({ action: "set_watched_signals", signals: list });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async removeWatchedSignal(path) {
    try {
      await backend.applyUiCommand({ action: "remove_signals", signals: [path] });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async runCone(signal, time) {
    const { workspace: ws, runGeneration } = get();
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
    echoStudioTcl(`drivers ${signal} -time ${t}`, "cone");
    studioCrossProbe.getState().dispatch({
      type: "trace.driverRequested",
      origin: "cone",
      signal,
      atCursor: t,
    });
    recordStudioTraceHop({
      direction: "driver",
      signal,
      atCursor: t,
      file: get().sourcePath ?? ws?.source_files[0] ?? "rtl",
      line: get().sourceLine || 1,
      scope: signal.includes(".") ? signal.slice(0, signal.lastIndexOf(".")) : "top",
      active: true,
    });
    try {
      await backend.runActiveDriverCone(signal, t, 6, true);
      if (runGeneration !== get().runGeneration) return;
      set({ selectedSignal: signal, statusMessage: `Causal cone computed for ${signal} @ t=${t}` });
      await get().refreshAll();
      if (runGeneration !== get().runGeneration) return;
      if ((get().workspace?.source_files.length ?? 0) > 0) {
        try {
          const trace = await backend.traceCodeSymbol({
            action: "drivers",
            symbol: signal,
            time: t,
          });
          if (runGeneration !== get().runGeneration) return;
          set({ lastCodeTrace: trace });
          const firstHit = trace.hits[0] ?? trace.declaration;
          if (firstHit && firstHit.file && firstHit.line > 0) {
            await get().focusSource(firstHit.file, firstHit.line);
          }
        } catch {
          // Non-fatal fallback when source trace is unavailable.
        }
      }
    } catch (e) {
      if (runGeneration === get().runGeneration) set({ errorMessage: String(e) });
    }
  },

  async runXOrigin(signal, time) {
    const ws = get().workspace;
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
    echoStudioTcl(`xorigin ${signal} -time ${t}`, "cone");
    try {
      await backend.runFindXOrigin(signal, t, true);
      set({ selectedSignal: signal, statusMessage: `X-Origin traced for ${signal} @ t=${t}` });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async runInspectAll(time) {
    const ws = get().workspace;
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
    try {
      await backend.runInspectState("*", t, 64, false);
      set({ statusMessage: `Inspected scope @ t=${t}` });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async runDiff(refPath, dutPath, clockSignal) {
    try {
      const pkt = await backend.runDiffTraces(refPath, dutPath, undefined, clockSignal, true);
      set({
        diffModalOpen: false,
        statusMessage: `diff_traces completed (${pkt.status ?? "ok"})`,
        errorMessage: null,
      });
      await get().refreshDiffOverlay();
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async resolveDecision(decisionId, optionId, note) {
    try {
      await backend.applyUiCommand({
        action: "resolve_decision",
        decision_id: decisionId,
        option_id: optionId,
        note: note?.trim() ? note.trim() : null,
      });
      await get().refreshAll();

      const ws = get().workspace;
      if (optionId === "focus_origin" && ws?.last_evidence?.kind === "find_x_origin") {
        const rawEv = ws.last_evidence as unknown as {
          x_origin_time?: number;
          payload?: { origin_time?: number };
        };
        const originT = Number(rawEv.payload?.origin_time ?? rawEv.x_origin_time ?? 0);
        const endMax = Math.max(20, ws.end_time);
        const ns = Math.max(0, originT - 15);
        const ne = Math.min(endMax, Math.max(ns + 40, originT + 45));
        await get().focusTime(ns, ne, originT, ws.ui_state.viewport.cursor_secondary);
      } else if (optionId === "inspect_all") {
        await get().runInspectAll();
      } else if (optionId === "ask_ollama") {
        await get().diagnoseOllama();
      }
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async dismissDecision(decisionId) {
    try {
      await backend.applyUiCommand({
        action: "dismiss_decision",
        decision_id: decisionId,
      });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async checkOllamaStatus(refresh = true) {
    try {
      const st = await backend.listOllamaModels(refresh);
      set((s) => ({
        ollamaStatus: st,
        copilotSettings: {
          ...s.copilotSettings,
          selected_model: st.selected_model ?? s.copilotSettings.selected_model ?? st.active_model,
        },
      }));
    } catch {
      // Keep previous status; never crash UI on probe failure.
    }
  },

  async setOllamaModel(model) {
    try {
      const st = await backend.setOllamaModel(model);
      set((s) => ({
        ollamaStatus: st,
        copilotSettings: {
          ...s.copilotSettings,
          selected_model: st.selected_model ?? model,
        },
      }));
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async setCopilotMode(mode) {
    set((s) => ({ copilotSettings: { ...s.copilotSettings, mode } }));
    try {
      const updated = await backend.setCopilotSettings({ mode });
      set({ copilotSettings: updated });
    } catch {
      // Keep local selection.
    }
  },

  async updateCopilotSettings(partial) {
    set((s) => ({ copilotSettings: { ...s.copilotSettings, ...partial } }));
    try {
      const updated = await backend.setCopilotSettings(partial);
      set({ copilotSettings: updated });
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async refreshThreads() {
    try {
      const list = await backend.listThreads();
      set({
        copilotThreads: list.threads,
        activeThreadId: list.active_thread_id,
      });
    } catch {
      // Ignore in legacy preview.
    }
  },

  async newCopilotThread(title) {
    try {
      const th = await backend.newThread(title);
      set({
        activeThreadId: th.id,
        copilotMessages: [],
        copilotMetrics: th.metrics ?? null,
      });
      await get().refreshThreads();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async switchCopilotThread(threadId) {
    try {
      const th = await backend.switchThread(threadId);
      const restored: CopilotMessage[] = (th.messages ?? []).map((m) => ({
        id: m.id,
        jobId: m.job_id,
        threadId: th.id,
        role: m.role,
        headline: m.headline,
        detail: m.detail,
        model: m.model || undefined,
        intent: m.intent,
        usedEvidence: m.used_evidence,
        cancelled: m.cancelled,
        citations: m.citations ?? [],
        toolCalls: (m.tool_calls ?? []).map((tc) => ({
          ...tc,
          status: tc.ok ? "done" : "error",
        })),
      }));
      set({
        activeThreadId: th.id,
        copilotMessages: restored,
        copilotMetrics: th.metrics ?? null,
      });
      await get().refreshThreads();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async clearCopilotThread() {
    try {
      const th = await backend.clearThread(get().activeThreadId);
      set({
        copilotMessages: [],
        copilotMetrics: th.metrics ?? null,
        statusMessage: "Cleared active Copilot thread",
      });
      await get().refreshThreads();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async compactCopilotThread() {
    try {
      const model =
        get().copilotSettings.selected_model ?? get().ollamaStatus?.active_model ?? null;
      const res = await backend.compactThread(get().activeThreadId, model);
      set((s) => ({
        copilotMetrics: res.metrics,
        statusMessage: `Compacted thread #${res.compaction_count} (${res.metrics.context_pct}% ctx)`,
        copilotMessages: [
          ...s.copilotMessages,
          {
            id: `compact-${Date.now()}`,
            threadId: res.thread_id,
            role: "assistant",
            headline: `Context Compacted (#${res.compaction_count})`,
            detail: res.summary,
            citations: [],
            metrics: res.metrics,
          },
        ],
      }));
      await get().refreshThreads();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async jumpToSignalTime(signal, time) {
    if (signal) {
      set({ selectedSignal: signal });
    }
    const ws = get().workspace;
    if (!ws) return;
    const vp = ws.ui_state.viewport;
    const endMax = Math.max(20, ws.end_time);
    const clamped = Math.max(0, Math.min(Math.round(time), endMax));
    const span = Math.max(20, vp.t_end - vp.t_start);
    const ns =
      clamped < vp.t_start || clamped > vp.t_end ? Math.max(0, clamped - Math.floor(span / 2)) : vp.t_start;
    const ne =
      clamped < vp.t_start || clamped > vp.t_end ? Math.min(endMax, Math.max(ns + 20, ns + span)) : vp.t_end;
    set({ activeDockPanel: "waveform" });
    await get().focusTime(ns, ne, clamped, vp.cursor_secondary);
  },

  async askOllama(question, mentions = []) {
    const trimmed = question.trim();
    if (!trimmed) return;
    if (trimmed === "/compact") {
      await get().compactCopilotThread();
      return;
    }
    if (trimmed === "/clear") {
      await get().clearCopilotThread();
      return;
    }

    const chosenModel =
      get().copilotSettings.selected_model ?? get().ollamaStatus?.active_model ?? null;
    const copilotMode = get().copilotSettings.mode;
    const threadId = get().activeThreadId;

    set((s) => ({
      aiLoading: true,
      aiProgressLabel: "Thinking…",
      errorMessage: null,
      copilotMessages: [
        ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
        {
          id: `u-${Date.now()}`,
          threadId,
          role: "user",
          headline: "You",
          detail: trimmed,
          citations: [],
        },
      ],
    }));

    if (isTauriRuntime()) {
      try {
        const job = await backend.startOllamaJob({
          mode: "ask",
          copilotMode,
          model: chosenModel,
          threadId,
          question: trimmed,
          signal: get().selectedSignal,
          time: get().workspace?.ui_state.viewport.cursor_primary ?? null,
          mentions,
        });
        set((s) => {
          // Upsert by jobId so an early SSE `ollama_job` never produces a duplicate bubble!
          const existingIdx = s.copilotMessages.findIndex((m) => m.jobId === job.job_id);
          const nextMsgs = [...s.copilotMessages];
          if (existingIdx < 0) {
            nextMsgs.push({
              id: `job-${job.job_id}`,
              jobId: job.job_id,
              threadId: job.thread_id ?? threadId,
              role: "assistant",
              headline: job.headline || "Copilot",
              detail: job.partial_text || "",
              model: chosenModel ?? undefined,
              intent: job.intent,
              usedEvidence: job.used_evidence,
              streaming: job.status === "running",
              citations: [],
              toolCalls: [],
            });
          }
          return {
            activeAiJobId: job.status === "running" ? job.job_id : null,
            aiLoading: job.status === "running",
            copilotMessages: nextMsgs,
          };
        });
        startAiFallbackPoller(get);
        return;
      } catch (e) {
        const msg = String(e);
        set((s) => ({
          aiLoading: false,
          activeAiJobId: null,
          aiProgressLabel: null,
          errorMessage: msg,
          copilotMessages: [
            ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
            { id: `e-${Date.now()}`, role: "error", headline: "Copilot Error", detail: msg, citations: [] },
          ],
        }));
        return;
      }
    }

    try {
      const res = await backend.askOllama(trimmed, {
        model: chosenModel,
        copilotMode,
        threadId,
        mentions,
      });
      set((s) => ({
        aiLoading: false,
        activeAiJobId: null,
        aiProgressLabel: null,
        workspace: res.workspace,
        copilotMetrics: res.metrics ?? s.copilotMetrics,
        copilotMessages: [
          ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
          {
            id: `a-${Date.now()}`,
            jobId: res.job_id,
            threadId: res.thread_id ?? threadId,
            role: "assistant",
            headline: res.headline,
            detail: res.detail,
            model: res.model,
            intent: res.intent,
            usedEvidence: res.used_evidence,
            cancelled: res.cancelled,
            toolsFallbackUsed: res.tools_fallback_used,
            citations: res.citations,
            toolCalls: (res.tool_calls ?? []).map((tc) => ({
              ...tc,
              status: tc.ok ? "done" : "error",
            })),
            metrics: res.metrics,
          },
        ],
      }));
      void get().refreshThreads();
      if (res.used_evidence) {
        await get().refreshWaveform();
      }
    } catch (e) {
      const msg = String(e);
      set((s) => ({
        aiLoading: false,
        activeAiJobId: null,
        aiProgressLabel: null,
        errorMessage: msg,
        copilotMessages: [
          ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
          { id: `e-${Date.now()}`, role: "error", headline: "Copilot Error", detail: msg, citations: [] },
        ],
      }));
    }
  },

  async diagnoseOllama(signal, time) {
    const chosenModel =
      get().copilotSettings.selected_model ?? get().ollamaStatus?.active_model ?? null;
    const threadId = get().activeThreadId;
    set((s) => ({
      aiLoading: true,
      aiProgressLabel: "Collecting svpp.evidence/1…",
      errorMessage: null,
      copilotMessages: s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
    }));

    if (isTauriRuntime()) {
      try {
        const job = await backend.startOllamaJob({
          mode: "diagnose",
          copilotMode: get().copilotSettings.mode,
          model: chosenModel,
          threadId,
          signal: signal ?? null,
          time: time ?? null,
          includeEvidence: true,
        });
        set((s) => {
          const existingIdx = s.copilotMessages.findIndex((m) => m.jobId === job.job_id);
          const nextMsgs = [...s.copilotMessages];
          if (existingIdx < 0) {
            nextMsgs.push({
              id: `job-${job.job_id}`,
              jobId: job.job_id,
              threadId: job.thread_id ?? threadId,
              role: "assistant",
              headline: job.headline || "Diagnosis",
              detail: job.partial_text || "",
              model: chosenModel ?? undefined,
              intent: job.intent,
              usedEvidence: true,
              streaming: job.status === "running",
              citations: [],
              toolCalls: [],
            });
          }
          return {
            activeAiJobId: job.status === "running" ? job.job_id : null,
            aiLoading: job.status === "running",
            copilotMessages: nextMsgs,
          };
        });
        startAiFallbackPoller(get);
        return;
      } catch (e) {
        const msg = String(e);
        set((s) => ({
          aiLoading: false,
          activeAiJobId: null,
          aiProgressLabel: null,
          errorMessage: msg,
          copilotMessages: [
            ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
            { id: `e-${Date.now()}`, role: "error", headline: "Copilot Diagnose Error", detail: msg, citations: [] },
          ],
        }));
        return;
      }
    }

    try {
      const res = await backend.diagnoseOllama(signal, time);
      set((s) => ({
        aiLoading: false,
        activeAiJobId: null,
        aiProgressLabel: null,
        workspace: res.workspace,
        copilotMetrics: res.metrics ?? s.copilotMetrics,
        copilotMessages: [
          ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
          {
            id: `d-${Date.now()}`,
            jobId: res.job_id,
            threadId: res.thread_id ?? threadId,
            role: "assistant",
            headline: res.headline,
            detail: res.detail,
            model: res.model,
            intent: res.intent,
            usedEvidence: true,
            cancelled: res.cancelled,
            citations: res.citations,
            toolCalls: (res.tool_calls ?? []).map((tc) => ({
              ...tc,
              status: tc.ok ? "done" : "error",
            })),
            metrics: res.metrics,
          },
        ],
      }));
      await get().refreshWaveform();
    } catch (e) {
      const msg = String(e);
      set((s) => ({
        aiLoading: false,
        activeAiJobId: null,
        aiProgressLabel: null,
        errorMessage: msg,
        copilotMessages: [
          ...s.copilotMessages.map((m) => (m.streaming ? { ...m, streaming: false } : m)),
          { id: `e-${Date.now()}`, role: "error", headline: "Copilot Diagnose Error", detail: msg, citations: [] },
        ],
      }));
    }
  },

  async cancelOllama() {
    const jobId = get().activeAiJobId;
    stopAiFallbackPoller();
    try {
      await backend.cancelOllamaJob(jobId ?? undefined);
    } catch {
      // Ignore cancel RPC errors if already finished.
    }
    set((s) => ({
      aiLoading: false,
      activeAiJobId: null,
      aiProgressLabel: null,
      copilotMessages: s.copilotMessages.map((m) =>
        m.streaming
          ? {
              ...m,
              streaming: false,
              cancelled: true,
              detail: m.detail ? `${m.detail}\n\n[cancelled]` : "Ollama request cancelled.",
            }
          : m,
      ),
    }));
  },

  ...createWaveLayoutSlice(set, get),
  ...createPanelsAndSessionSlice(set, get),
}));
