// Central Zustand workbench store synchronizing `WorkspaceSummary`,
// `WaveformWindowPayload`, CodeMirror source text, Dockview layout presets,
// HITL decisions, intent-aware streaming Ollama copilot messages, Ollama health,
// and live `/ui/events` SSE pushes (with graceful polling fallback).

import { create } from "zustand";
import { backend, isTauriRuntime } from "../backend";
import { applyTheme, DEFAULT_THEME_ID, loadSavedTheme, STUDIO_THEMES, type ThemeId } from "../themes";
import {
  normalizeWcpColor,
  parseGtkw,
  parseSvppSession,
  serializeGtkw,
  serializeSvppSession,
} from "../waveform/gtkw";
import {
  createMarker,
  deleteMarker,
  normalizeMarkers,
  recolorMarker,
  renameMarker,
} from "../waveform/markers";
import { resolveTimescale, snapToTimescale } from "../waveform/timescale";
import type {
  ActiveForceEntry,
  ActiveLoadsPayload,
  AssertionsReportPayload,
  BreakpointEntry,
  BreakpointKind,
  ChatMetricsPayload,
  CopilotErrorEvent,
  CopilotMessage,
  CopilotMode,
  CopilotSettings,
  CopilotThreadSummary,
  CopilotTokenEvent,
  CopilotToolCallRecord,
  CopilotToolDoneEvent,
  CopilotToolStartEvent,
  CoverageReportPayload,
  DemoKey,
  DiagnosticsReportPayload,
  DiffOverlayPayload,
  LayoutPreset,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaStatusPayload,
  PowerReportPayload,
  Radix,
  RefClockConfig,
  RewindResponse,
  SimControlAction,
  SourceFocus,
  SseTransportMode,
  SvppSessionFile,
  SvppwLayout,
  ThemeMode,
  TraceColorPreset,
  TraceGroup,
  TraceSignalConfig,
  UiState,
  UvmReportPayload,
  VerifyPatchReceipt,
  WaveDiagramPatch,
  WaveMarker,
  WaveRelation,
  WaveTimeFold,
  WaveformWindowPayload,
  WcpSignalColorEvent,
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
  whatIfInitialTab: "whatif" | "force";
  whatIfTargetSignal: string | null;
  whatIfLoading: boolean;
  whatIfResult: WhatIfResponse | null;
  traceGroups: TraceGroup[];
  traceSignalConfigs: Record<string, TraceSignalConfig>;
  expandedBuses: string[];
  waveMarkers: WaveMarker[];
  waveRelations: WaveRelation[];
  waveTimeFolds: WaveTimeFold[];
  refClock: RefClockConfig | null;
  showCausalArrows: boolean;
  snapToEdge: boolean;
  zoomHistory: { t_start: number; t_end: number }[];
  zoomHistoryIndex: number;
  coverageReport: CoverageReportPayload | null;
  powerReport: PowerReportPayload | null;
  assertionsReport: AssertionsReportPayload | null;
  diagnosticsReport: DiagnosticsReportPayload | null;
  activeForces: ActiveForceEntry[];
  breakpoints: BreakpointEntry[];
  simBusy: boolean;
  aiLoading: boolean;
  activeAiJobId: string | null;
  aiProgressLabel: string | null;
  ollamaStatus: OllamaStatusPayload | null;
  sseMode: SseTransportMode;
  copilotMessages: CopilotMessage[];
  copilotThreads: CopilotThreadSummary[];
  activeThreadId: string;
  copilotSettings: CopilotSettings;
  copilotMetrics: ChatMetricsPayload | null;
  statusMessage: string | null;
  errorMessage: string | null;
  activeDockPanel: string | null;
  lastActiveLoads: ActiveLoadsPayload | null;
  showSvaOverlay: boolean;
  showUpfOverlay: boolean;
  showDiffOverlay: boolean;
  diffOverlay: DiffOverlayPayload | null;
  marchingMode: boolean;
  uvmReport: UvmReportPayload | null;
  lastVerifyReceipt: VerifyPatchReceipt | null;

  init: () => Promise<void>;
  refreshAll: () => Promise<void>;
  refreshWaveform: () => Promise<void>;
  handleLiveUiState: (state: UiState) => Promise<void>;
  handleWcpSignalColor: (ev: WcpSignalColorEvent) => void;
  reloadWorkspace: () => Promise<void>;
  runTraceLoads: (signal: string, time?: number) => Promise<ActiveLoadsPayload | null>;
  setShowSvaOverlay: (enabled: boolean) => void;
  setShowUpfOverlay: (enabled: boolean) => void;
  setShowDiffOverlay: (enabled: boolean) => void;
  setMarchingMode: (enabled: boolean) => void;
  refreshDiffOverlay: () => Promise<void>;
  clearDiffOverlay: () => Promise<void>;
  rewindToTime: (time: number) => Promise<RewindResponse | null>;
  refreshUvm: () => Promise<void>;
  verifyRtlPatch: (
    path: string,
    source: string,
    messageId?: string,
  ) => Promise<VerifyPatchReceipt | null>;
  exportGtkw: (download?: boolean) => string;
  importGtkw: (gtkwText: string) => Promise<void>;
  serializeSvppSession: () => SvppSessionFile;
  exportSession: (download?: boolean) => string;
  importSession: (jsonText: string) => Promise<void>;
  handleOllamaStatus: (status: OllamaStatusPayload) => void;
  handleOllamaChunk: (chunk: OllamaChunkEvent) => void;
  handleOllamaJob: (job: OllamaJobStatus) => Promise<void>;
  handleCopilotToolStart: (ev: CopilotToolStartEvent) => void;
  handleCopilotToolDone: (ev: CopilotToolDoneEvent) => void;
  handleCopilotToken: (ev: CopilotTokenEvent) => void;
  handleCopilotDone: (job: OllamaJobStatus) => Promise<void>;
  handleCopilotError: (ev: CopilotErrorEvent) => void;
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
  openWhatIf: (signal?: string | null, tab?: "whatif" | "force") => void;
  setWhatIfOpen: (open: boolean) => void;
  openDockPanel: (panelKey: string) => void;
  clearBanner: () => void;

  addSignalsToWaveform: (paths: string[]) => Promise<void>;
  moveWatchedSignalTo: (fromPath: string, toPath: string) => Promise<void>;
  setSignalConfig: (path: string, partial: Partial<TraceSignalConfig>) => void;
  toggleExpandBus: (path: string) => void;
  createTraceGroup: (name: string, initialSignal?: string, parentId?: string | null) => string;
  renameTraceGroup: (groupId: string, name: string) => void;
  toggleTraceGroup: (groupId: string) => void;
  deleteTraceGroup: (groupId: string) => void;
  assignSignalToGroup: (path: string, groupId: string | null) => void;
  serializeSvppwLayout: () => SvppwLayout;
  saveSvppwLayout: () => string;
  loadSvppwLayout: (jsonText: string) => Promise<void>;
  addWaveMarker: (time: number, label?: string, color?: TraceColorPreset) => WaveMarker;
  renameWaveMarker: (id: string, label: string) => void;
  recolorWaveMarker: (id: string, color: TraceColorPreset) => void;
  deleteWaveMarker: (id: string) => void;
  addWaveRelation: (rel: Omit<WaveRelation, "id"> & { id?: string }) => WaveRelation;
  deleteWaveRelation: (id: string) => void;
  clearWaveRelations: () => void;
  addTimeFold: (tStart: number, tEnd: number, label?: string, id?: string) => WaveTimeFold;
  removeTimeFold: (id: string) => void;
  clearTimeFolds: () => void;
  setRefClock: (cfg: RefClockConfig | null) => void;
  setShowCausalArrows: (show: boolean) => void;
  applyWaveDiagramPatch: (patch: WaveDiagramPatch) => Promise<void>;
  setSnapToEdge: (enabled: boolean) => void;
  zoomToWindow: (tStart: number, tEnd: number) => Promise<void>;
  zoomBack: () => Promise<void>;
  zoomForward: () => Promise<void>;
  whySignalValue: (path: string) => Promise<void>;
  goToSignalSource: (path: string) => Promise<void>;

  refreshCoverage: () => Promise<void>;
  refreshPower: () => Promise<void>;
  refreshAssertions: () => Promise<void>;
  refreshDiagnostics: () => Promise<void>;
  refreshBreakpoints: () => Promise<void>;
  refreshPanels: () => Promise<void>;
  forceSignal: (path: string, value: string) => Promise<void>;
  depositSignal: (path: string, value: string) => Promise<void>;
  releaseSignal: (path: string) => Promise<void>;
  addBreakpoint: (bp: {
    kind: BreakpointKind;
    file?: string;
    line?: number;
    signal?: string;
    condition_value?: string;
    time?: number;
  }) => Promise<void>;
  toggleBreakpoint: (id: number) => Promise<void>;
  deleteBreakpoint: (id: number) => Promise<void>;
  toggleLineBreakpoint: (file: string, line: number) => Promise<void>;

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
  setOllamaModel: (model: string | null) => Promise<void>;
  setCopilotMode: (mode: CopilotMode) => Promise<void>;
  updateCopilotSettings: (partial: Partial<CopilotSettings>) => Promise<void>;
  refreshThreads: () => Promise<void>;
  newCopilotThread: (title?: string) => Promise<void>;
  switchCopilotThread: (threadId: string) => Promise<void>;
  clearCopilotThread: () => Promise<void>;
  compactCopilotThread: () => Promise<void>;
  jumpToSignalTime: (signal: string | null, time: number) => Promise<void>;
  askOllama: (question: string, mentions?: string[]) => Promise<void>;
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
let viewportReqSeq = 0;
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
  showCausalArrows: true,
  snapToEdge: true,
  zoomHistory: [],
  lastActiveLoads: null,
  showSvaOverlay: true,
  showUpfOverlay: true,
  showDiffOverlay: true,
  diffOverlay: null,
  marchingMode: false,
  uvmReport: null,
  lastVerifyReceipt: null,
  zoomHistoryIndex: -1,
  coverageReport: null,
  powerReport: null,
  assertionsReport: null,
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
    void get().checkOllamaStatus(true);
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
        zoomHistory: [],
        zoomHistoryIndex: -1,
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
        zoomHistory: [],
        zoomHistoryIndex: -1,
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
            ...s.traceGroups.length >= 0 ? s.traceSignalConfigs : s.traceSignalConfigs,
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
    const markerCnt = layout.markers?.length ?? 0;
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
      statusMessage: cfg ? `Reference clock: ${cfg.signal} (${cfg.edge ?? "posedge"})` : "Cleared reference clock",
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
    // Fallback: compute driver cone which populates focused_source from WaveDb
    await get().runCone(path);
    const focus = get().workspace?.focused_source;
    if (focus) {
      set({ activeDockPanel: "source" });
      await get().focusSource(focus.file, focus.line);
    }
  },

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
      set({
        selectedSignal: signal,
        lastActiveLoads: res,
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
      statusMessage: `Exported GTKWave .gtkw (${s.workspace?.ui_state.watched_signals.length ?? 0} signals)`,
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
}));
