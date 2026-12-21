// Type definitions and shared Zustand slice helpers for `useStudioStore`.

import { applyTheme, loadSavedTheme, type ThemeId } from "../themes";
import type {
  ActiveForceEntry,
  ActiveLoadsPayload,
  AssertionsReportPayload,
  AssertionSummary,
  BreakpointEntry,
  BreakpointKind,
  ChatMetricsPayload,
  CodeTraceAction,
  CodeTraceResult,
  CopilotErrorEvent,
  CopilotMessage,
  CopilotMode,
  CopilotSettings,
  CopilotThreadSummary,
  CopilotTokenEvent,
  CopilotToolDoneEvent,
  CopilotToolStartEvent,
  CoverageReportPayload,
  DemoKey,
  DiagnosticsReportPayload,
  DiffOverlayPayload,
  FocusMode,
  LayoutPreset,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaStatusPayload,
  PowerReportPayload,
  Radix,
  RefClockConfig,
  RewindResponse,
  SimControlAction,
  SourceOutlinePayload,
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

/** Complete state and action contract for the central SV++ Zustand store. */
export interface StudioStore {
  workspace: WorkspaceSummary | null;
  waveform: WaveformWindowPayload | null;
  sourcePath: string | null;
  sourceText: string;
  sourceLine: number;
  sourceOutline: SourceOutlinePayload | null;
  lastCodeTrace: CodeTraceResult | null;
  selectedSignal: string | null;
  radix: Radix;
  layoutPreset: LayoutPreset;
  focusMode: FocusMode;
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
  runGeneration: number;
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
  pickAndLoadFolder: (maxTime?: number) => Promise<void>;
  attachSources: (path?: string, kind?: "folder" | "file") => Promise<void>;
  refreshSourceOutline: () => Promise<void>;
  traceCodeSymbol: (
    action: CodeTraceAction,
    symbol: string,
    file?: string | null,
    line?: number,
    time?: number,
  ) => Promise<CodeTraceResult | null>;
  clearCodeTrace: () => void;

  focusSource: (file: string, line: number) => Promise<void>;
  selectSignal: (path: string | null) => void;
  setRadix: (radix: Radix) => void;
  setLayoutPreset: (preset: LayoutPreset) => void;
  setFocusMode: (mode: FocusMode) => void;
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
  beginRun: () => void;
  refreshAssertions: () => Promise<void>;
  inspectFailure: (selected?: AssertionSummary) => Promise<void>;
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

/** Zustand state setter passed into store slice factories. */
export type StoreSet = (
  partial: Partial<StudioStore> | ((state: StudioStore) => Partial<StudioStore>),
) => void;
/** Zustand state getter passed into store slice factories. */
export type StoreGet = () => StudioStore;

const FOCUS_MODE_STORAGE_KEY = "svpp.focusMode";

/**
 * Loads the persisted workbench focus mode from `localStorage`, falling back
 * to `"debug"` when unavailable or unrecognized.
 */
export function initialFocusMode(): FocusMode {
  if (typeof window === "undefined") return "debug";
  try {
    const saved = window.localStorage.getItem(FOCUS_MODE_STORAGE_KEY);
    if (saved === "debug" || saved === "uvm" || saved === "signoff" || saved === "whatif") {
      return saved;
    }
  } catch {
    // ignore storage errors
  }
  return "debug";
}

/** Persists the active workbench focus mode to `localStorage`. */
export function saveFocusMode(mode: FocusMode): void {
  if (typeof window === "undefined") return;
  try {
    window.localStorage.setItem(FOCUS_MODE_STORAGE_KEY, mode);
  } catch {
    // ignore storage errors
  }
}

/** Resolves the initial theme ID from `localStorage` or {@link DEFAULT_THEME_ID}. */
export function initialTheme(): ThemeId {
  return loadSavedTheme();
}

/** Applies and persists the active theme ID to `document.documentElement`. */
export function applyThemeAttr(theme: ThemeId): void {
  applyTheme(theme, true);
}
