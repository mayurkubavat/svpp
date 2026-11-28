// Central Zustand workbench store synchronizing `WorkspaceSummary`,
// `WaveformWindowPayload`, CodeMirror source text, Dockview layout presets,
// HITL decisions, intent-aware streaming Ollama copilot messages, Ollama health,
// and live `/ui/events` SSE pushes (with graceful polling fallback).

import { create } from "zustand";
import { backend, isTauriRuntime } from "../backend";
import { applyTheme, DEFAULT_THEME_ID, loadSavedTheme, STUDIO_THEMES, type ThemeId } from "../themes";
import type {
  CopilotMessage,
  DemoKey,
  LayoutPreset,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaStatusPayload,
  Radix,
  SimControlAction,
  SourceFocus,
  SseTransportMode,
  ThemeMode,
  UiState,
  WaveformWindowPayload,
  WhatIfForceInput,
  WhatIfResponse,
  WorkspaceSummary,
} from "../types";

export interface StudioStore {
  workspace: WorkspaceSummary | null;
  waveform: WaveformWindowPayload | null;
  sourcePath: string | null;
  sourceText: string;
  sourceLine: number;
  selectedSignal: string | null;
  radix: Radix;
  layoutPreset: LayoutPreset;
  theme: ThemeMode;
  showWelcome: boolean;
  paletteOpen: boolean;
  shortcutsOpen: boolean;
  diffModalOpen: boolean;
  whatIfOpen: boolean;
  whatIfTargetSignal: string | null;
  whatIfLoading: boolean;
  whatIfResult: WhatIfResponse | null;
  simBusy: boolean;
  aiLoading: boolean;
  activeAiJobId: string | null;
  aiProgressLabel: string | null;
  ollamaStatus: OllamaStatusPayload | null;
  sseMode: SseTransportMode;
  copilotMessages: CopilotMessage[];
  statusMessage: string | null;
  errorMessage: string | null;
  activeDockPanel: string | null;

  init: () => Promise<void>;
  refreshAll: () => Promise<void>;
  refreshWaveform: () => Promise<void>;
  handleLiveUiState: (state: UiState) => Promise<void>;
  handleOllamaStatus: (status: OllamaStatusPayload) => void;
  handleOllamaChunk: (chunk: OllamaChunkEvent) => void;
  handleOllamaJob: (job: OllamaJobStatus) => Promise<void>;
  setSseMode: (mode: SseTransportMode) => void;

  loadDemo: (demo: DemoKey) => Promise<void>;
  loadFile: (path: string, maxTime?: number) => Promise<void>;
  pickAndLoadFile: (maxTime?: number) => Promise<void>;

  focusSource: (file: string, line: number) => Promise<void>;
  selectSignal: (path: string | null) => void;
  setRadix: (radix: Radix) => void;
  setLayoutPreset: (preset: LayoutPreset) => void;
  toggleTheme: () => void;
  setTheme: (theme: ThemeMode) => void;
  setShowWelcome: (open: boolean) => void;
  setPaletteOpen: (open: boolean) => void;
  setShortcutsOpen: (open: boolean) => void;
  setDiffModalOpen: (open: boolean) => void;
  openWhatIf: (signal?: string | null) => void;
  setWhatIfOpen: (open: boolean) => void;
  clearBanner: () => void;

  simControl: (action: SimControlAction, ticks?: number) => Promise<void>;
  runWhatIf: (forces: WhatIfForceInput[], ticks: number, atTime?: number) => Promise<void>;
  jumpToWhatIfSignal: (path: string, tStart: number, tEnd: number) => Promise<void>;

  focusTime: (
    tStart: number,
    tEnd: number,
    c1: number | null,
    c2: number | null,
  ) => Promise<void>;
  zoomBy: (factor: number, anchorTime?: number) => Promise<void>;
  fitAll: () => Promise<void>;
  toggleWatchSignal: (path: string) => Promise<void>;
  reorderWatchedSignal: (path: string, delta: -1 | 1) => Promise<void>;
  removeWatchedSignal: (path: string) => Promise<void>;

  runCone: (signal: string, time?: number) => Promise<void>;
  runXOrigin: (signal: string, time?: number) => Promise<void>;
  runInspectAll: (time?: number) => Promise<void>;
  runDiff: (refPath: string, dutPath?: string, clockSignal?: string) => Promise<void>;

  resolveDecision: (decisionId: number, optionId: string, note?: string) => Promise<void>;
  dismissDecision: (decisionId: number) => Promise<void>;

  checkOllamaStatus: (refresh?: boolean) => Promise<void>;
  askOllama: (question: string) => Promise<void>;
  diagnoseOllama: (signal?: string, time?: number) => Promise<void>;
  cancelOllama: () => Promise<void>;
}

function initialTheme(): ThemeId {
  return loadSavedTheme();
}

function applyThemeAttr(theme: ThemeId) {
  applyTheme(theme, true);
}

let aiFallbackPollTimer: ReturnType<typeof setInterval> | null = null;
function stopAiFallbackPoller() {
  if (aiFallbackPollTimer !== null) {
    clearInterval(aiFallbackPollTimer);
    aiFallbackPollTimer = null;
  }
}

export const useStudioStore = create<StudioStore>((set, get) => ({
  workspace: null,
  waveform: null,
  sourcePath: null,
  sourceText: "",
  sourceLine: 1,
  selectedSignal: null,
  radix: "hex",
  layoutPreset: "debug",
  theme: initialTheme(),
  showWelcome: false,
  paletteOpen: false,
  shortcutsOpen: false,
  diffModalOpen: false,
  whatIfOpen: false,
  whatIfTargetSignal: null,
  whatIfLoading: false,
  whatIfResult: null,
  simBusy: false,
  aiLoading: false,
  activeAiJobId: null,
  aiProgressLabel: null,
  ollamaStatus: null,
  sseMode: isTauriRuntime() ? "sse" : "mock",
  copilotMessages: [],
  statusMessage: null,
  errorMessage: null,
  activeDockPanel: null,

  async init() {
    applyThemeAttr(get().theme);
    await get().refreshAll();
    void get().checkOllamaStatus(true);
  },

  async refreshAll() {
    try {
      const ws = await backend.getWorkspaceSummary();
      const wave = await backend.getWaveformWindow();
      set((s) => ({
        workspace: ws,
        waveform: wave,
        ollamaStatus: ws.ollama_status?.checked ? ws.ollama_status : s.ollamaStatus,
        errorMessage: null,
      }));

      const focus: SourceFocus | null =
        ws.focused_source ??
        (ws.source_files[0] ? { file: ws.source_files[0], line: 1 } : null);
      if (focus && (focus.file !== get().sourcePath || !get().sourceText)) {
        await get().focusSource(focus.file, focus.line);
      } else if (focus) {
        set({ sourceLine: focus.line });
      }
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async refreshWaveform() {
    try {
      const wave = await backend.getWaveformWindow();
      set({ waveform: wave });
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async handleLiveUiState(state: UiState) {
    const cur = get().workspace;
    if (cur && cur.ui_state.revision === state.revision) return;
    await get().refreshAll();
    if (state.active_panel) {
      set({ activeDockPanel: state.active_panel });
    }
  },

  handleOllamaStatus(status) {
    set({ ollamaStatus: status });
  },

  handleOllamaChunk(chunk) {
    set((s) => {
      const idx = s.copilotMessages.findIndex((m) => m.jobId === chunk.job_id);
      if (idx < 0) return s;
      const next = [...s.copilotMessages];
      const cur = next[idx];
      next[idx] = {
        ...cur,
        detail: cur.detail + chunk.delta,
        streaming: true,
      };
      return {
        copilotMessages: next,
        aiProgressLabel: `Streaming… (${chunk.accumulated_len} chars)`,
      };
    });
  },

  async handleOllamaJob(job) {
    const terminal = job.status === "completed" || job.status === "cancelled" || job.status === "error";
    if (terminal) {
      stopAiFallbackPoller();
    }
    set((s) => {
      const idx = s.copilotMessages.findIndex((m) => m.jobId === job.job_id);
      const nextMsgs = [...s.copilotMessages];
      const msg: CopilotMessage = {
        id: idx >= 0 ? nextMsgs[idx].id : `job-${job.job_id}`,
        jobId: job.job_id,
        role: job.status === "error" ? "error" : "assistant",
        headline: job.headline || (job.used_evidence ? "Ollama Answer" : "Ollama Assistant"),
        detail: terminal ? job.detail : (job.partial_text || (idx >= 0 ? nextMsgs[idx].detail : "")),
        model: job.model || undefined,
        intent: job.intent,
        usedEvidence: job.used_evidence,
        streaming: job.status === "running",
        cancelled: job.cancelled,
        citations: job.citations ?? [],
      };
      if (idx >= 0) {
        nextMsgs[idx] = msg;
      } else if (job.job_id) {
        nextMsgs.push(msg);
      }

      const isActive = s.activeAiJobId === job.job_id || s.activeAiJobId === null;
      return {
        copilotMessages: nextMsgs,
        aiLoading: isActive ? !terminal : s.aiLoading,
        activeAiJobId: isActive && terminal ? null : (job.status === "running" ? job.job_id : s.activeAiJobId),
        aiProgressLabel: terminal
          ? null
          : job.used_evidence
            ? "Analyzing svpp.evidence/1…"
            : "Generating reply…",
      };
    });

    if (terminal && job.used_evidence) {
      await get().refreshAll();
    }
  },

  setSseMode(sseMode) {
    set({ sseMode });
  },

  async loadDemo(demo) {
    try {
      const ws = await backend.loadDemo(demo);
      const wave = await backend.getWaveformWindow();
      set({
        workspace: ws,
        waveform: wave,
        showWelcome: false,
        sourcePath: null,
        sourceText: "",
        statusMessage: `Loaded ${ws.title}`,
        errorMessage: null,
      });
      const focus =
        ws.focused_source ??
        (ws.source_files[0] ? { file: ws.source_files[0], line: 1 } : null);
      if (focus) await get().focusSource(focus.file, focus.line);
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async loadFile(path, maxTime) {
    try {
      const ws = await backend.loadFile(path, maxTime);
      const wave = await backend.getWaveformWindow();
      set({
        workspace: ws,
        waveform: wave,
        showWelcome: false,
        sourcePath: null,
        sourceText: "",
        statusMessage: `Loaded ${ws.title}`,
        errorMessage: null,
      });
      const focus =
        ws.focused_source ??
        (ws.source_files[0] ? { file: ws.source_files[0], line: 1 } : null);
      if (focus) await get().focusSource(focus.file, focus.line);
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async pickAndLoadFile(maxTime) {
    try {
      const picked = await backend.pickNativeFile();
      if (picked) {
        await get().loadFile(picked, maxTime);
      }
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async focusSource(file, line) {
    try {
      const res = await backend.getSourceFile(file);
      set({ sourcePath: res.path, sourceText: res.text, sourceLine: Math.max(1, line) });
    } catch (e) {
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
    set({ layoutPreset });
  },

  toggleTheme() {
    const cur = get().theme;
    const idx = STUDIO_THEMES.findIndex((t) => t.id === cur);
    const next: ThemeId =
      idx >= 0 ? STUDIO_THEMES[(idx + 1) % STUDIO_THEMES.length].id : DEFAULT_THEME_ID;
    applyThemeAttr(next);
    set({ theme: next });
  },

  setTheme(theme) {
    applyThemeAttr(theme);
    set({ theme });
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

  openWhatIf(signal) {
    set((s) => ({
      whatIfOpen: true,
      whatIfTargetSignal: signal ?? s.selectedSignal ?? s.whatIfTargetSignal,
    }));
  },

  setWhatIfOpen(whatIfOpen) {
    set({ whatIfOpen });
  },

  clearBanner() {
    set({ statusMessage: null, errorMessage: null });
  },

  async simControl(action, ticks) {
    set({ simBusy: true, errorMessage: null });
    try {
      const ws = await backend.simControl(action, ticks);
      const wave = await backend.getWaveformWindow();
      set({
        simBusy: false,
        workspace: ws,
        waveform: wave,
        statusMessage: `Sim ${action} → t=${ws.sim_control.time} (Δ=${ws.sim_control.delta_count}, ${ws.sim_control.stop_reason})`,
      });
    } catch (e) {
      set({ simBusy: false, errorMessage: String(e) });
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
    const endMax = Math.max(20, ws?.end_time ?? 100);
    const ns = Math.max(0, Math.min(Math.round(tStart), endMax - 1));
    const ne = Math.max(ns + 1, Math.min(Math.round(tEnd), endMax));
    try {
      await backend.applyUiCommand({
        action: "focus_time",
        t_start: ns,
        t_end: ne,
        cursor_primary: c1 !== null ? Math.max(0, Math.round(c1)) : null,
        cursor_secondary: c2 !== null ? Math.max(0, Math.round(c2)) : null,
      });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async zoomBy(factor, anchorTime) {
    const ws = get().workspace;
    if (!ws) return;
    const vp = ws.ui_state.viewport;
    const endMax = Math.max(20, ws.end_time);
    const span = Math.max(2, vp.t_end - vp.t_start);
    const anchor =
      anchorTime ??
      (vp.cursor_primary !== null && vp.cursor_primary >= vp.t_start && vp.cursor_primary <= vp.t_end
        ? vp.cursor_primary
        : vp.t_start + span / 2);
    const newSpan = Math.max(4, Math.min(endMax, Math.round(span * factor)));
    const rel = Math.max(0, Math.min(1, (anchor - vp.t_start) / span));
    let ns = Math.round(anchor - newSpan * rel);
    let ne = ns + newSpan;
    if (ns < 0) {
      ns = 0;
      ne = Math.min(endMax, newSpan);
    }
    if (ne > endMax) {
      ne = endMax;
      ns = Math.max(0, endMax - newSpan);
    }
    await get().focusTime(ns, Math.max(ns + 1, ne), vp.cursor_primary, vp.cursor_secondary);
  },

  async fitAll() {
    const ws = get().workspace;
    if (!ws) return;
    const vp = ws.ui_state.viewport;
    await get().focusTime(0, Math.max(20, ws.end_time), vp.cursor_primary, vp.cursor_secondary);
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
    const ws = get().workspace;
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
    try {
      await backend.runActiveDriverCone(signal, t, 6, true);
      set({ selectedSignal: signal, statusMessage: `Causal cone computed for ${signal} @ t=${t}` });
      await get().refreshAll();
    } catch (e) {
      set({ errorMessage: String(e) });
    }
  },

  async runXOrigin(signal, time) {
    const ws = get().workspace;
    const t = time ?? ws?.ui_state.viewport.cursor_primary ?? ws?.end_time ?? 0;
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
      const st = await backend.checkOllamaStatus(refresh);
      set({ ollamaStatus: st });
    } catch {
      // Keep previous status; never crash UI on probe failure.
    }
  },

  async askOllama(question) {
    const trimmed = question.trim();
    if (!trimmed) return;
    set((s) => ({
      aiLoading: true,
      aiProgressLabel: "Thinking…",
      errorMessage: null,
      copilotMessages: [
        ...s.copilotMessages,
        { id: `u-${Date.now()}`, role: "user", headline: "You", detail: trimmed, citations: [] },
      ],
    }));

    if (isTauriRuntime()) {
      try {
        const job = await backend.startOllamaJob({ mode: "ask", question: trimmed });
        set((s) => ({
          activeAiJobId: job.job_id,
          copilotMessages: [
            ...s.copilotMessages,
            {
              id: `job-${job.job_id}`,
              jobId: job.job_id,
              role: "assistant",
              headline: job.headline || "Ollama Assistant",
              detail: job.partial_text || "",
              intent: job.intent,
              usedEvidence: job.used_evidence,
              streaming: true,
              citations: [],
            },
          ],
        }));
        // Safety poll in case SSE is degraded to polling mode.
        stopAiFallbackPoller();
        aiFallbackPollTimer = setInterval(async () => {
          const curId = get().activeAiJobId;
          if (!curId) {
            stopAiFallbackPoller();
            return;
          }
          try {
            const latest = await backend.getOllamaJob(curId);
            if (latest.job_id === curId && latest.status !== "running") {
              await get().handleOllamaJob(latest);
            }
          } catch {
            // Ignore transient polling errors.
          }
        }, 600);
        return;
      } catch (e) {
        const msg = String(e);
        set((s) => ({
          aiLoading: false,
          activeAiJobId: null,
          aiProgressLabel: null,
          errorMessage: msg,
          copilotMessages: [
            ...s.copilotMessages,
            { id: `e-${Date.now()}`, role: "error", headline: "Ollama Error", detail: msg, citations: [] },
          ],
        }));
        return;
      }
    }

    try {
      const res = await backend.askOllama(trimmed);
      set((s) => ({
        aiLoading: false,
        activeAiJobId: null,
        aiProgressLabel: null,
        workspace: res.workspace,
        copilotMessages: [
          ...s.copilotMessages,
          {
            id: `a-${Date.now()}`,
            jobId: res.job_id,
            role: "assistant",
            headline: res.headline,
            detail: res.detail,
            model: res.model,
            intent: res.intent,
            usedEvidence: res.used_evidence,
            cancelled: res.cancelled,
            citations: res.citations,
          },
        ],
      }));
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
          ...s.copilotMessages,
          { id: `e-${Date.now()}`, role: "error", headline: "Ollama Error", detail: msg, citations: [] },
        ],
      }));
    }
  },

  async diagnoseOllama(signal, time) {
    set({ aiLoading: true, aiProgressLabel: "Collecting svpp.evidence/1…", errorMessage: null });

    if (isTauriRuntime()) {
      try {
        const job = await backend.startOllamaJob({
          mode: "diagnose",
          signal: signal ?? null,
          time: time ?? null,
          includeEvidence: true,
        });
        set((s) => ({
          activeAiJobId: job.job_id,
          copilotMessages: [
            ...s.copilotMessages,
            {
              id: `job-${job.job_id}`,
              jobId: job.job_id,
              role: "assistant",
              headline: job.headline || "Diagnosis",
              detail: job.partial_text || "",
              intent: job.intent,
              usedEvidence: true,
              streaming: true,
              citations: [],
            },
          ],
        }));
        stopAiFallbackPoller();
        aiFallbackPollTimer = setInterval(async () => {
          const curId = get().activeAiJobId;
          if (!curId) {
            stopAiFallbackPoller();
            return;
          }
          try {
            const latest = await backend.getOllamaJob(curId);
            if (latest.job_id === curId && latest.status !== "running") {
              await get().handleOllamaJob(latest);
            }
          } catch {
            // Ignore transient polling errors.
          }
        }, 600);
        return;
      } catch (e) {
        const msg = String(e);
        set((s) => ({
          aiLoading: false,
          activeAiJobId: null,
          aiProgressLabel: null,
          errorMessage: msg,
          copilotMessages: [
            ...s.copilotMessages,
            { id: `e-${Date.now()}`, role: "error", headline: "Ollama Diagnose Error", detail: msg, citations: [] },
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
        copilotMessages: [
          ...s.copilotMessages,
          {
            id: `d-${Date.now()}`,
            jobId: res.job_id,
            role: "assistant",
            headline: res.headline,
            detail: res.detail,
            model: res.model,
            intent: res.intent,
            usedEvidence: true,
            cancelled: res.cancelled,
            citations: res.citations,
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
          ...s.copilotMessages,
          { id: `e-${Date.now()}`, role: "error", headline: "Ollama Diagnose Error", detail: msg, citations: [] },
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
}));
