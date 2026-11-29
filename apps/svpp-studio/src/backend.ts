// Unified zero-Rust backend transport:
// - Native C++23 `svpp-studio` host (`WKWebView` on macOS, `WebKitGTK` on Linux,
//   or headless SSH `--web` mode) via loopback `POST /api/rpc`, `GET /ui/state`,
//   and live Server-Sent Events `GET /ui/events` (with automatic polling fallback)
// - SEP-1865 MCP App iframe (`mcpBridge`)
// - Stateful deterministic browser / Vitest fallback (`mockData`)

import { parseOllamaJob, parseOllamaStatus } from "./contracts/evidenceContract";
import { isMcpAppSurface, mcpBridge } from "./mcpApp";
import {
  createMockWaveformWindow,
  createMockWorkspace,
  createMockXOriginEvidence,
  DEMO_SOURCES,
} from "./mockData";
import type {
  ActiveForceEntry,
  ActiveLoadsPayload,
  AssertionsReportPayload,
  BreakpointEntry,
  BreakpointKind,
  BreakpointsResponse,
  CancelOllamaJobResponse,
  CopilotCompactResult,
  CopilotErrorEvent,
  CopilotMode,
  CopilotSettings,
  CopilotThreadDetailPayload,
  CopilotThreadListPayload,
  CopilotTokenEvent,
  CopilotToolDoneEvent,
  CopilotToolStartEvent,
  CoverageReportPayload,
  DeltaCyclesPayload,
  DemoKey,
  DiagnosticsReportPayload,
  DiffOverlayPayload,
  EvidencePacket,
  ForceActionResponse,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaModelInfo,
  OllamaResponsePayload,
  OllamaStatusPayload,
  PowerReportPayload,
  PromptIntentKind,
  RewindResponse,
  SimControlAction,
  SourceFilePayload,
  SseTransportMode,
  StartOllamaJobRequest,
  UiState,
  UvmReportPayload,
  VerifyPatchReceipt,
  WaveDiagramPatch,
  WaveformWindowPayload,
  WcpSignalColorEvent,
  WhatIfForceInput,
  WhatIfResponse,
  WorkspaceSummary,
} from "./types";

export type UnlistenFn = () => void;

export interface StudioEventHandlers {
  onUiState?: (state: UiState) => void;
  onLayoutLoaded?: (rawJson: string) => void;
  onWaveDiagramPatch?: (patch: WaveDiagramPatch) => void;
  onWcpSignalColor?: (ev: WcpSignalColorEvent) => void;
  onOllamaStatus?: (status: OllamaStatusPayload) => void;
  onOllamaChunk?: (chunk: OllamaChunkEvent) => void;
  onOllamaJob?: (job: OllamaJobStatus) => void;
  onCopilotToolStart?: (ev: CopilotToolStartEvent) => void;
  onCopilotToolDone?: (ev: CopilotToolDoneEvent) => void;
  onCopilotToken?: (ev: CopilotTokenEvent) => void;
  onCopilotDone?: (job: OllamaJobStatus) => void;
  onCopilotError?: (ev: CopilotErrorEvent) => void;
  onTransportChange?: (mode: SseTransportMode) => void;
}

export const isTauriRuntime = (): boolean =>
  typeof window !== "undefined" &&
  !(import.meta as unknown as { env?: { VITEST?: unknown; MODE?: string } }).env?.VITEST &&
  (import.meta as unknown as { env?: { MODE?: string } }).env?.MODE !== "test" &&
  window.location.protocol === "http:" &&
  (window.location.hostname === "127.0.0.1" || window.location.hostname === "localhost") &&
  window.location.port !== "";

export const isNativeMacOsRuntime = (): boolean => {
  if (typeof window === "undefined") return false;
  const w = window as unknown as {
    __SVPP_NATIVE_MACOS__?: boolean;
    webkit?: { messageHandlers?: { svppWindow?: unknown } };
  };
  if (w.__SVPP_NATIVE_MACOS__ || w.webkit?.messageHandlers?.svppWindow) {
    return true;
  }
  return (
    typeof document !== "undefined" &&
    document.documentElement?.dataset?.platform === "macos"
  );
};

async function invoke<T>(method: string, args: Record<string, unknown> = {}): Promise<T> {
  const resp = await fetch("/api/rpc", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ method, args }),
  });
  if (!resp.ok) {
    throw new Error(`SV++ host RPC '${method}' failed (${resp.status})`);
  }
  return (await resp.json()) as T;
}

async function invokeEndpoint<T>(
  endpoint: string,
  body?: Record<string, unknown>,
): Promise<T> {
  const resp = await fetch(endpoint, {
    method: body ? "POST" : "GET",
    headers: body ? { "Content-Type": "application/json" } : undefined,
    body: body ? JSON.stringify(body) : undefined,
  });
  if (!resp.ok) {
    throw new Error(`SV++ host endpoint '${endpoint}' failed (${resp.status})`);
  }
  return (await resp.json()) as T;
}

/**
 * Connects to the C++23 host `/ui/events` SSE stream with automatic fallback to
 * `/ui/state` polling when EventSource is unavailable or disconnects.
 */
export function connectLiveEventStream(
  handlers: StudioEventHandlers,
  options?: {
    eventsUrl?: string;
    stateUrl?: string;
    pollIntervalMs?: number;
    EventSourceCtor?: typeof EventSource;
    fetchImpl?: typeof fetch;
  },
): UnlistenFn {
  const eventsUrl = options?.eventsUrl ?? "/ui/events";
  const stateUrl = options?.stateUrl ?? "/ui/state";
  const pollIntervalMs = options?.pollIntervalMs ?? 500;
  const ESCtor =
    options?.EventSourceCtor ?? (typeof EventSource !== "undefined" ? EventSource : undefined);
  const fetchFn = options?.fetchImpl ?? fetch;

  let closed = false;
  let lastRev = -1;
  let pollTimer: ReturnType<typeof setInterval> | null = null;
  let es: EventSource | null = null;

  const emitUiState = (st: UiState) => {
    if (st && typeof st.revision === "number" && st.revision !== lastRev) {
      lastRev = st.revision;
      handlers.onUiState?.(st);
    }
  };

  const pollOnce = async () => {
    if (closed) return;
    try {
      const resp = await fetchFn(stateUrl);
      if (!resp.ok || closed) return;
      const st = (await resp.json()) as UiState;
      emitUiState(st);
    } catch {
      // Ignore transient poll errors while host restarts or shuts down.
    }
  };

  const startPolling = () => {
    if (closed || pollTimer !== null) return;
    handlers.onTransportChange?.("polling");
    void pollOnce();
    pollTimer = setInterval(() => {
      void pollOnce();
    }, pollIntervalMs);
  };

  const stopPolling = () => {
    if (pollTimer !== null) {
      clearInterval(pollTimer);
      pollTimer = null;
    }
  };

  if (ESCtor) {
    try {
      es = new ESCtor(eventsUrl);
      es.onopen = () => {
        if (closed) return;
        stopPolling();
        handlers.onTransportChange?.("sse");
      };
      es.addEventListener("ui_state", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          emitUiState(JSON.parse(raw) as UiState);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("layout_loaded", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw === "string" && raw.trim().startsWith("{")) {
          handlers.onLayoutLoaded?.(raw);
        }
      });
      es.addEventListener("wave_diagram_patch", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as WaveDiagramPatch;
          if (parsed && typeof parsed === "object") {
            handlers.onWaveDiagramPatch?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("wcp_signal_color", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as WcpSignalColorEvent;
          if (parsed && typeof parsed.signal === "string" && typeof parsed.color === "string") {
            handlers.onWcpSignalColor?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_status", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaStatus(JSON.parse(raw));
          if (parsed) handlers.onOllamaStatus?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_chunk", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as OllamaChunkEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onOllamaChunk?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_job", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onOllamaJob?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_tool_start", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotToolStartEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolStart?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_tool_done", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotToolDoneEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolDone?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_token", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotTokenEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onCopilotToken?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_done", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onCopilotDone?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_error", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotErrorEvent;
          if (parsed && typeof parsed.error === "string") {
            handlers.onCopilotError?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.onerror = () => {
        if (closed) return;
        startPolling();
      };
    } catch {
      startPolling();
    }
  } else {
    startPolling();
  }

  return () => {
    closed = true;
    stopPolling();
    es?.close();
    es = null;
  };
}

// Stateful in-memory mock controller used outside live host (browser preview / Vitest).
let mockState: WorkspaceSummary = createMockWorkspace("x-origin");
const mockListeners = new Set<(state: UiState) => void>();
const mockEventListeners = new Set<StudioEventHandlers>();
let mockJobSeq = 0;
let mockActiveJob: OllamaJobStatus | null = null;
let mockCancelRequested = false;
let mockActiveForces: ActiveForceEntry[] = [];
let mockBreakpointSeq = 2;
let mockBreakpoints: BreakpointEntry[] = [
  {
    id: 1,
    kind: "line",
    enabled: true,
    file: "demo/x_origin_pipe.sv",
    line: 15,
    hit_count: 1,
  },
  {
    id: 2,
    kind: "signal",
    enabled: true,
    signal: "x_origin_pipe.data_out",
    condition_value: "8'hxx",
    hit_count: 1,
  },
];

function buildMockCoverage(): CoverageReportPayload {
  return {
    overall_pct: 76.4,
    functional_pct: 72.5,
    code_coverage: {
      line: { covered: 28, total: 34, pct: 82.4 },
      branch: { covered: 11, total: 16, pct: 68.8 },
      toggle: { covered: 44, total: 56, pct: 78.6 },
      fsm: { covered: 6, total: 8, pct: 75.0 },
    },
    covergroups: [
      {
        name: "cg_pipe_txn",
        pct: 72.5,
        samples: 24,
        coverpoints: [
          {
            name: "cp_rst_phase",
            pct: 100.0,
            bins: [
              { name: "b_rst_low", hits: 3, goal: 1, pct: 100.0 },
              { name: "b_rst_high", hits: 21, goal: 1, pct: 100.0 },
            ],
          },
          {
            name: "cp_data_range",
            pct: 50.0,
            bins: [
              { name: "b_zero", hits: 0, goal: 1, pct: 0.0 },
              { name: "b_low", hits: 14, goal: 1, pct: 100.0 },
              { name: "b_mid", hits: 10, goal: 1, pct: 100.0 },
              { name: "b_high", hits: 0, goal: 1, pct: 0.0 },
            ],
          },
        ],
        crosses: [
          { name: "x_rst_x_data", pct: 62.5, covered: 5, total: 8 },
        ],
      },
    ],
    ucis_available: true,
    ucis_xml_preview: `<UCIS version="1.0" design="${mockState.title}" overall_pct="76.4" functional_pct="72.5" />`,
  };
}

function buildMockPower(): PowerReportPayload {
  return {
    upf_version: "IEEE 1801-2018 (UPF 3.1)",
    active_pst_state: "ACTIVE_NORM",
    domains: [
      {
        name: "PD_TOP",
        scope: "x_origin_pipe",
        state: "ON",
        supply_net: "VDD_AON",
        voltage: "0.85V",
        isolation_strategy: null,
        retention_strategy: null,
        corrupted_signals: 0,
      },
      {
        name: "PD_PIPE",
        scope: "x_origin_pipe.stage1",
        state: "RETENTION",
        supply_net: "VDD_PIPE_SW",
        voltage: "0.65V",
        isolation_strategy: "iso_pipe_clamp0 (clamp=0)",
        retention_strategy: "ret_stage_ff (save/restore)",
        corrupted_signals: 1,
      },
    ],
    lint_findings: [
      {
        id: "upf-lint-1",
        severity: "warning",
        code: "UPF-W204",
        domain: "PD_PIPE",
        message: "Register stage1_q lacks retention attribute in PD_PIPE sleep transition.",
        loc: "demo/x_origin_pipe.sv:6",
      },
      {
        id: "upf-lint-2",
        severity: "info",
        code: "UPF-I102",
        domain: "PD_TOP",
        message: "Always-on supply VDD_AON verified across 2 power states.",
        loc: null,
      },
    ],
    transitions: [
      { time: 0, from_state: "BOOT", to_state: "ACTIVE_NORM" },
      { time: 15, from_state: "ACTIVE_NORM", to_state: "PIPE_RET" },
    ],
  };
}

function buildMockAssertions(): AssertionsReportPayload {
  return {
    passed: 2,
    failed: 1,
    vacuous: 1,
    covered: 1,
    items: [
      {
        id: "sva-1",
        label: "a_no_x_data_out",
        kind: "assert",
        status: "FAIL",
        pass_count: 2,
        fail_count: 3,
        vacuous_count: 0,
        cover_count: 0,
        first_fail_time: 35,
        first_hit_time: 15,
        loc: "demo/x_origin_pipe.sv:34",
        message: "data_out became 8'hxx after reset deassertion",
      },
      {
        id: "sva-2",
        label: "a_rst_clears_stage2",
        kind: "assert",
        status: "PASS",
        pass_count: 4,
        fail_count: 0,
        vacuous_count: 0,
        cover_count: 0,
        first_fail_time: null,
        first_hit_time: 10,
        loc: "demo/x_origin_pipe.sv:16",
        message: "stage2_q cleanly initialized on !rst_n",
      },
      {
        id: "sva-3",
        label: "a_stall_hold",
        kind: "assert",
        status: "VACUOUS",
        pass_count: 0,
        fail_count: 0,
        vacuous_count: 6,
        cover_count: 0,
        first_fail_time: null,
        first_hit_time: 20,
        loc: "demo/x_origin_pipe.sv:32",
        message: "Antecedent never triggered in window",
      },
      {
        id: "sva-4",
        label: "c_pipe_active",
        kind: "cover",
        status: "COVERED",
        pass_count: 0,
        fail_count: 0,
        vacuous_count: 0,
        cover_count: 5,
        first_fail_time: null,
        first_hit_time: 25,
        loc: "demo/x_origin_pipe.sv:33",
        message: "Pipeline active transfer covered",
      },
    ],
  };
}

function buildMockDiagnostics(): DiagnosticsReportPayload {
  return {
    error_count: 1,
    warning_count: 2,
    items: [
      {
        id: "diag-1",
        code: "W2104",
        severity: "warning",
        message: "Sequential register 'stage1_q' is not assigned in async/sync reset branch",
        file: "demo/x_origin_pipe.sv",
        line: 15,
        col: 5,
        snippet: "    if (!rst_n) begin // stage1_q omitted!",
        caret_len: 10,
      },
      {
        id: "diag-2",
        code: "E3012",
        severity: "error",
        message: "X-propagation detected on output port 'data_out' at t=35",
        file: "demo/x_origin_pipe.sv",
        line: 34,
        col: 7,
        snippet: "      data_out <= stage2_q;",
        caret_len: 8,
      },
      {
        id: "diag-3",
        code: "W1088",
        severity: "warning",
        message: "Implicit width match on 8-bit addition expression",
        file: "demo/x_origin_pipe.sv",
        line: 32,
        col: 19,
        snippet: "      stage1_q <= stage1_q + data_in;",
        caret_len: 18,
      },
    ],
  };
}

const DEFAULT_MOCK_MODEL_INFOS: OllamaModelInfo[] = [
  {
    name: "qwen2.5-coder:7b",
    size_bytes: 4_700_000_000,
    parameter_size: "7.6B",
    quantization: "Q4_K_M",
    family: "qwen2",
    loaded_in_vram: true,
    context_length: 32768,
    capabilities: { tools: true, chat: true, vision: false, vision_only_warning: false },
  },
  {
    name: "gemma3:12b",
    size_bytes: 8_100_000_000,
    parameter_size: "12.2B",
    quantization: "Q4_K_M",
    family: "gemma3",
    loaded_in_vram: false,
    context_length: 32768,
    capabilities: { tools: false, chat: true, vision: false, vision_only_warning: false },
  },
  {
    name: "qwen2.5vl:7b",
    size_bytes: 6_000_000_000,
    parameter_size: "8.3B",
    quantization: "Q4_K_M",
    family: "qwen25vl",
    loaded_in_vram: false,
    context_length: 32768,
    capabilities: { tools: false, chat: true, vision: true, vision_only_warning: true },
  },
];

let mockOllamaStatus: OllamaStatusPayload = {
  checked: true,
  reachable: true,
  url: "http://127.0.0.1:11434",
  host: "127.0.0.1",
  port: 11434,
  models: ["qwen2.5-coder:7b", "gemma3:12b", "qwen2.5vl:7b"],
  model_infos: structuredClone(DEFAULT_MOCK_MODEL_INFOS),
  fast_model: "gemma3:12b",
  coder_model: "qwen2.5-coder:7b",
  selected_model: "qwen2.5-coder:7b",
  active_model: "qwen2.5-coder:7b",
  error: null,
  checked_at_ms: Date.now(),
};

let mockCopilotSettings: CopilotSettings = {
  mode: "agent",
  keep_alive: "60m",
  custom_instructions: "",
  selected_model: "qwen2.5-coder:7b",
};

let mockThreadSeq = 1;
let mockThreads: CopilotThreadDetailPayload[] = [
  {
    id: "thread-1",
    title: "New Chat",
    turn_count: 0,
    compaction_count: 0,
    keep_alive: "60m",
    messages: [],
  },
];
let mockActiveThreadId = "thread-1";

function notifyMock() {
  for (const cb of mockListeners) cb(mockState.ui_state);
  for (const h of mockEventListeners) h.onUiState?.(mockState.ui_state);
}

function classifyMockIntent(question: string): { intent: PromptIntentKind; usedEvidence: boolean } {
  const lower = question.trim().toLowerCase().replace(/[!?.]+$/g, "");
  if (
    !lower ||
    ["hi", "hello", "hey", "thanks", "thank you", "help"].includes(lower) ||
    lower.includes("what is sv++") ||
    lower.includes("who are you")
  ) {
    return { intent: "conversational", usedEvidence: false };
  }
  const hasDebugCue =
    /\b(x-origin|x origin|x-prop|stage1_q|stage2_q|data_out|bus|count|driver|cone|waveform|trace|diff|t_div|assertion|reset|why is|why did|value of|inspect|diagnose)\b/.test(
      lower,
    );
  if (!hasDebugCue) {
    if (/\b(systemverilog|verilog|always_ff|always_comb|uvm|sva|systemc|upf)\b/.test(lower)) {
      return { intent: "general_sv", usedEvidence: false };
    }
    return { intent: "conversational", usedEvidence: false };
  }
  if (/\b(driver|cone|drives)\b/.test(lower)) {
    return { intent: "driver_cone_debug", usedEvidence: true };
  }
  if (/\b(x-origin|x origin|stage1_q|data_out|\bx\b)\b/.test(lower)) {
    return { intent: "x_origin_debug", usedEvidence: true };
  }
  return { intent: "signal_debug", usedEvidence: true };
}

export function resetMockBackend(demo: DemoKey = "x-origin"): void {
  mockState = createMockWorkspace(demo);
  mockJobSeq = 0;
  mockActiveJob = null;
  mockCancelRequested = false;
  mockOllamaStatus = {
    checked: true,
    reachable: true,
    url: "http://127.0.0.1:11434",
    host: "127.0.0.1",
    port: 11434,
    models: ["qwen2.5-coder:7b", "gemma3:12b", "qwen2.5vl:7b"],
    model_infos: structuredClone(DEFAULT_MOCK_MODEL_INFOS),
    fast_model: "gemma3:12b",
    coder_model: "qwen2.5-coder:7b",
    selected_model: "qwen2.5-coder:7b",
    active_model: "qwen2.5-coder:7b",
    error: null,
    checked_at_ms: Date.now(),
  };
  mockCopilotSettings = {
    mode: "agent",
    keep_alive: "60m",
    custom_instructions: "",
    selected_model: "qwen2.5-coder:7b",
  };
  mockThreadSeq = 1;
  mockThreads = [
    {
      id: "thread-1",
      title: "New Chat",
      turn_count: 0,
      compaction_count: 0,
      keep_alive: "60m",
      messages: [],
    },
  ];
  mockActiveThreadId = "thread-1";
  mockActiveForces = [];
  mockBreakpointSeq = 2;
  mockBreakpoints = [
    {
      id: 1,
      kind: "line",
      enabled: true,
      file: "demo/x_origin_pipe.sv",
      line: 15,
      hit_count: 1,
    },
    {
      id: 2,
      kind: "signal",
      enabled: true,
      signal: "x_origin_pipe.data_out",
      condition_value: "8'hxx",
      hit_count: 1,
    },
  ];
}

function applyMockUiCommand(cmd: Record<string, unknown>): UiState {
  const action = String(cmd.action ?? cmd.command ?? "");
  const ui: UiState = {
    ...mockState.ui_state,
    viewport: { ...mockState.ui_state.viewport },
    watched_signals: [...mockState.ui_state.watched_signals],
    highlighted_cone: [...mockState.ui_state.highlighted_cone],
    annotations: [...mockState.ui_state.annotations],
    decisions: mockState.ui_state.decisions.map((d) => ({ ...d })),
    revision: mockState.ui_state.revision + 1,
  };

  switch (action) {
    case "set_panel":
      ui.active_panel = String(cmd.panel ?? ui.active_panel);
      break;
    case "focus_time":
      ui.viewport = {
        t_start: Number(cmd.t_start ?? ui.viewport.t_start),
        t_end: Number(cmd.t_end ?? ui.viewport.t_end),
        cursor_primary:
          cmd.cursor_primary === undefined
            ? ui.viewport.cursor_primary
            : (cmd.cursor_primary as number | null),
        cursor_secondary:
          cmd.cursor_secondary === undefined
            ? ui.viewport.cursor_secondary
            : (cmd.cursor_secondary as number | null),
      };
      break;
    case "add_signals": {
      const add = Array.isArray(cmd.signals) ? (cmd.signals as string[]) : [];
      for (const s of add) {
        if (!ui.watched_signals.includes(s)) ui.watched_signals.push(s);
      }
      break;
    }
    case "set_watched_signals":
      ui.watched_signals = Array.isArray(cmd.signals) ? [...(cmd.signals as string[])] : [];
      break;
    case "remove_signals": {
      const rem = new Set(Array.isArray(cmd.signals) ? (cmd.signals as string[]) : []);
      ui.watched_signals = ui.watched_signals.filter((s) => !rem.has(s));
      break;
    }
    case "highlight_cone":
      ui.highlighted_cone = Array.isArray(cmd.signals) ? [...(cmd.signals as string[])] : [];
      break;
    case "select_scope":
      ui.selected_scope = String(cmd.scope ?? "");
      break;
    case "add_annotation":
      ui.annotations.push({
        id: ui.annotations.length + 1,
        time: Number(cmd.time ?? 0),
        signal_path: (cmd.signal_path as string | null) ?? null,
        label: String(cmd.label ?? "Annotation"),
        severity: (cmd.severity as "info" | "warning" | "error") ?? "info",
      });
      break;
    case "clear_annotations":
      ui.annotations = [];
      break;
    case "propose_decision": {
      const nextId = ui.decisions.reduce((m, d) => Math.max(m, d.id), 0) + 1;
      const rawOpts = Array.isArray(cmd.options)
        ? (cmd.options as { id: string; label: string; description?: string }[])
        : [];
      ui.decisions.push({
        id: nextId,
        title: String(cmd.title ?? "Agent Decision"),
        summary: String(cmd.summary ?? ""),
        options: rawOpts.map((o) => ({
          id: String(o.id),
          label: String(o.label),
          description: String(o.description ?? ""),
        })),
        status: { state: "pending" },
      });
      if (cmd._from_mcp) {
        mockState = {
          ...mockState,
          mcp_decision_ids: [...mockState.mcp_decision_ids, nextId],
          mcp_bridge: {
            ...mockState.mcp_bridge,
            commands_processed: mockState.mcp_bridge.commands_processed + 1,
            last_command: `propose_decision "${String(cmd.title ?? "Agent Decision")}"`,
          },
        };
      }
      break;
    }
    case "resolve_decision": {
      const id = Number(cmd.decision_id);
      const optionId = String(cmd.option_id ?? "");
      const note = cmd.note ? String(cmd.note) : null;
      ui.decisions = ui.decisions.map((d) =>
        d.id === id ? { ...d, status: { state: "resolved", option_id: optionId, note } } : d,
      );
      break;
    }
    case "dismiss_decision": {
      const id = Number(cmd.decision_id);
      ui.decisions = ui.decisions.map((d) =>
        d.id === id ? { ...d, status: { state: "dismissed" } } : d,
      );
      break;
    }
    default:
      break;
  }

  mockState = {
    ...mockState,
    ui_state: ui,
    scopes: mockState.scopes.map((sc) => ({
      ...sc,
      signals: sc.signals.map((sig) => ({
        ...sig,
        watched: ui.watched_signals.includes(sig.path),
        in_cone: ui.highlighted_cone.includes(sig.path),
      })),
    })),
  };
  notifyMock();
  return ui;
}

export const backend = {
  async getWorkspaceSummary(): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("get_workspace_summary");
    }
    return structuredClone({
      ...mockState,
      ollama_status: mockOllamaStatus,
      ai_job: mockActiveJob,
      ai_busy: mockActiveJob?.status === "running",
    });
  },

  async loadDemo(demo: DemoKey): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("load_demo", { demo });
    }
    mockState = createMockWorkspace(demo);
    notifyMock();
    return structuredClone(mockState);
  },

  async loadFile(path: string, maxTime?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("load_file", { path, maxTime });
    }
    mockState = {
      ...mockState,
      title: `File: ${path.split("/").pop() ?? path}`,
      source_path: path,
      console: [
        ...mockState.console,
        { source: "system", headline: `Loaded ${path}`, detail: `max_time=${maxTime ?? 200}` },
      ],
    };
    notifyMock();
    return structuredClone(mockState);
  },

  async pickNativeFile(): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("pick_native_file");
    }
    return null;
  },

  async pickNativeFolder(): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("pick_folder");
    }
    return null;
  },

  async openFolder(path: string, maxTime?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("open_folder", { path, maxTime });
    }
    mockState = {
      ...mockState,
      title: `Folder: ${path.split("/").pop() ?? path}`,
      source_path: path,
      console: [
        ...mockState.console,
        { source: "system", headline: `Loaded folder ${path}`, detail: `max_time=${maxTime ?? 200}` },
      ],
    };
    notifyMock();
    return structuredClone(mockState);
  },

  async saveFileDialog(opts?: {
    title?: string;
    defaultName?: string;
    extensions?: string[];
    kind?: "layout" | "ucis" | "vcd" | "fst";
  }): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("save_file_dialog", {
        title: opts?.title ?? null,
        defaultName: opts?.defaultName ?? null,
        extensions: opts?.extensions ?? null,
        kind: opts?.kind ?? "layout",
      });
    }
    return null;
  },

  async saveLayoutAs(opts?: {
    path?: string | null;
    content?: string;
    layout?: Record<string, unknown>;
    defaultName?: string;
  }): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }>(
        "save_layout_as",
        {
          path: opts?.path ?? null,
          content: opts?.content ?? null,
          layout: opts?.layout ?? null,
          defaultName: opts?.defaultName ?? "waveform.svppw",
        },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  async exportUcis(
    path?: string | null,
  ): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }>(
        "export_ucis",
        { path: path ?? null },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  async exportWaveform(opts?: {
    path?: string | null;
    format?: "vcd" | "fst";
  }): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }>(
        "export_waveform",
        { path: opts?.path ?? null, format: opts?.format ?? "" },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  async getUiState(): Promise<UiState> {
    if (isTauriRuntime()) {
      return invoke<UiState>("get_ui_state");
    }
    return structuredClone(mockState.ui_state);
  },

  async applyUiCommand(command: Record<string, unknown>): Promise<UiState> {
    if (isTauriRuntime()) {
      return invoke<UiState>("apply_ui_command", { command });
    }
    if (isMcpAppSurface) {
      try {
        return await mcpBridge.callTool<UiState>("ui_control", command);
      } catch {
        // Fallback to local state when host does not expose ui_control.
      }
    }
    return applyMockUiCommand(command);
  },

  async getLoadedLayout(): Promise<string | null> {
    if (isTauriRuntime()) {
      const raw = await invoke<unknown>("get_loaded_layout", {});
      if (!raw) return null;
      return typeof raw === "string" ? raw : JSON.stringify(raw);
    }
    return null;
  },

  async applyWaveDiagram(patch: WaveDiagramPatch): Promise<WaveDiagramPatch> {
    if (isTauriRuntime()) {
      return invoke<WaveDiagramPatch>("apply_wave_diagram", { patch });
    }
    return patch;
  },

  async getWaveDiagram(): Promise<WaveDiagramPatch | null> {
    if (isTauriRuntime()) {
      const raw = await invoke<WaveDiagramPatch | null>("get_wave_diagram", {});
      return raw && typeof raw === "object" ? raw : null;
    }
    return null;
  },

  async getWaveformWindow(
    signals?: string[],
    tStart?: number,
    tEnd?: number,
  ): Promise<WaveformWindowPayload> {
    if (isTauriRuntime()) {
      return invoke<WaveformWindowPayload>("get_waveform_window", {
        signals: signals ?? null,
        tStart: tStart ?? null,
        tEnd: tEnd ?? null,
      });
    }
    return createMockWaveformWindow(mockState);
  },

  async getDeltaCycles(time?: number, signals?: string[]): Promise<DeltaCyclesPayload> {
    if (isTauriRuntime()) {
      return invoke<DeltaCyclesPayload>("get_delta_cycles", {
        time: time ?? null,
        signals: signals ?? null,
      });
    }
    const wave = createMockWaveformWindow(mockState);
    const qTime = time ?? wave.cursor_primary ?? wave.end_time;
    const targetRows =
      signals && signals.length > 0
        ? wave.rows.filter((r) => signals.includes(r.path))
        : wave.rows;
    const transitions = targetRows.flatMap((row, idx) => {
      const seg = row.segments.find((s) => s.t_start === qTime);
      if (!seg) return [];
      return [
        {
          path: row.path,
          width: row.width,
          time: qTime,
          delta: idx % 3,
          value: seg.value,
          hex: seg.hex,
          has_x: seg.has_x,
          has_z: seg.has_z,
          forced: seg.forced,
          source_loc: mockState.focused_source
            ? `${mockState.focused_source.file}:${mockState.focused_source.line}`
            : null,
        },
      ];
    });
    return {
      time: qTime,
      timeunit_exp: wave.timeunit_exp,
      timeprecision_exp: wave.timeprecision_exp,
      time_precision_step: wave.time_precision_step,
      time_unit_label: wave.time_unit_label,
      timescale_str: wave.timescale_str,
      total: transitions.length,
      transitions,
    };
  },

  async runInspectState(
    query: string,
    time: number,
    maxSignals = 64,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_inspect_state", {
        query,
        time,
        maxSignals,
        syncUi,
      });
    }
    const pkt: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "inspect_state",
      status: "ok",
      token_estimate: 210,
      max_tokens: 1800,
      truncated: false,
      payload: {
        time,
        query,
        total_matched: mockState.signal_count,
        returned: mockState.signal_count,
        x_count: 2,
        z_count: 0,
        forced_count: 0,
        signals: mockState.scopes.flatMap((sc) =>
          sc.signals.map((s) => ({
            path: s.path,
            width: s.width,
            value: s.value_at_c1,
            has_x: s.has_x,
            has_z: s.has_z,
          })),
        ),
      },
    };
    mockState = { ...mockState, last_evidence: pkt };
    notifyMock();
    return pkt;
  },

  async runActiveDriverCone(
    signal: string,
    time: number,
    maxDepth = 6,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_active_driver_cone", {
        signal,
        time,
        maxDepth,
        syncUi,
      });
    }
    const pkt: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "active_driver_cone",
      status: "ok",
      token_estimate: 380,
      max_tokens: 1800,
      truncated: false,
      payload: {
        target: signal,
        query_time: time,
        max_depth: maxDepth,
        cone_hash: "fnv1a64:9c4a12ef",
        root_causes: ["x_origin_pipe.stage1_q"],
        chain: [
          {
            depth: 0,
            path: signal,
            time,
            delta: 1,
            value: "8'hxx",
            has_x: true,
            has_z: false,
            forced: false,
            source: "dynamic",
            process: "always_ff_2",
            stmt_id: 14,
            loc: "demo/x_origin_pipe.sv:34",
            branches: [
              { loc: "demo/x_origin_pipe.sv:27", kind: "if", condition: "!rst_n", evaluated: "1'b0", taken: false },
            ],
            upstream: ["x_origin_pipe.stage2_q"],
          },
          {
            depth: 1,
            path: "x_origin_pipe.stage2_q",
            time: Math.max(0, time - 10),
            delta: 1,
            value: "8'hxx",
            has_x: true,
            has_z: false,
            forced: false,
            source: "dynamic",
            process: "always_ff_2",
            stmt_id: 13,
            loc: "demo/x_origin_pipe.sv:33",
            branches: [
              { loc: "demo/x_origin_pipe.sv:27", kind: "if", condition: "!rst_n", evaluated: "1'b0", taken: false },
            ],
            upstream: ["x_origin_pipe.stage1_q"],
          },
          {
            depth: 2,
            path: "x_origin_pipe.stage1_q",
            time: 0,
            delta: 0,
            value: "8'hxx",
            has_x: true,
            has_z: false,
            forced: false,
            source: "primary_or_unattributed",
            process: "always_ff_1",
            stmt_id: 4,
            loc: "demo/x_origin_pipe.sv:6",
            branches: [
              { loc: "demo/x_origin_pipe.sv:15", kind: "if", condition: "!rst_n", evaluated: "1'b1", taken: true },
            ],
            upstream: [],
          },
        ],
      },
    };
    mockState = {
      ...mockState,
      last_evidence: pkt,
      focused_source: { file: "demo/x_origin_pipe.sv", line: 34 },
      ui_state: {
        ...mockState.ui_state,
        highlighted_cone: [signal, "x_origin_pipe.stage2_q", "x_origin_pipe.stage1_q"],
        revision: mockState.ui_state.revision + 1,
      },
    };
    notifyMock();
    return pkt;
  },

  async runFindXOrigin(signal: string, time: number, syncUi = true): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_find_x_origin", { signal, time, syncUi });
    }
    const pkt = createMockXOriginEvidence();
    mockState = {
      ...mockState,
      last_evidence: pkt,
      focused_source: { file: "demo/x_origin_pipe.sv", line: 6 },
    };
    notifyMock();
    return pkt;
  },

  async runWaveWindow(
    signals: string[],
    tStart: number,
    tEnd: number,
    syncUi = false,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_wave_window", {
        signals,
        tStart,
        tEnd,
        syncUi,
      });
    }
    const pkt: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "query_wave_window",
      status: "ok",
      token_estimate: 195,
      max_tokens: 1800,
      truncated: false,
      payload: { t_start: tStart, t_end: tEnd, signals },
    };
    mockState = { ...mockState, last_evidence: pkt };
    notifyMock();
    return pkt;
  },

  async runDiffTraces(
    refPath: string,
    dutPath?: string,
    maxTime?: number,
    clockSignal?: string,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_diff_traces", {
        refPath,
        dutPath: dutPath ?? null,
        maxTime: maxTime ?? null,
        clockSignal: clockSignal ?? null,
        syncUi,
      });
    }
    const pkt: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "diff_traces",
      status: "diverged",
      token_estimate: 320,
      max_tokens: 1800,
      truncated: false,
      payload: {
        equivalent: false,
        t_div: 35,
        compared_ports: 3,
        divergences: [
          {
            time: 35,
            ref_signal: "sc_model.data_out",
            dut_signal: "x_origin_pipe.data_out",
            ref_value: "8'h01",
            dut_value: "8'hxx",
          },
        ],
        x_guard_violations: [
          {
            time: 35,
            ref_signal: "sc_model.data_out",
            dut_signal: "x_origin_pipe.data_out",
            dut_value: "8'hxx",
          },
        ],
        local_causal_cone: [],
      },
    };
    mockState = { ...mockState, last_evidence: pkt };
    notifyMock();
    return pkt;
  },

  async simControl(action: SimControlAction, ticks?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("sim_control", {
        action,
        ticks: ticks ?? null,
      });
    }
    const sc = { ...mockState.sim_control };
    const vp = { ...mockState.ui_state.viewport };
    let label = "";
    switch (action) {
      case "reset":
        sc.time = 0;
        sc.delta_count = 0;
        sc.stop_reason = "ready";
        sc.finished = false;
        vp.t_start = 0;
        vp.t_end = 20;
        vp.cursor_primary = 0;
        label = "Reset live simulator to t=0";
        break;
      case "step_delta":
        sc.delta_count += 1;
        sc.stop_reason = "step_complete";
        sc.finished = false;
        vp.cursor_primary = sc.time;
        label = `Step Δ -> t=${sc.time} (Δ=${sc.delta_count})`;
        break;
      case "step_time":
        sc.time = Math.min(sc.max_time, sc.time + 5);
        sc.delta_count += 2;
        sc.stop_reason = sc.time >= sc.max_time ? "finished" : "step_complete";
        sc.finished = sc.time >= sc.max_time;
        vp.t_end = Math.max(vp.t_end, sc.time, 20);
        vp.cursor_primary = sc.time;
        label = `Step Time -> t=${sc.time} (Δ=${sc.delta_count})`;
        break;
      case "run_ticks": {
        const step = Math.max(1, ticks ?? 50);
        sc.time = Math.min(sc.max_time, sc.time + step);
        sc.delta_count += 12;
        sc.stop_reason = sc.time >= sc.max_time ? "finished" : "time_limit";
        sc.finished = sc.time >= sc.max_time;
        vp.t_end = Math.max(vp.t_end, sc.time, 20);
        vp.cursor_primary = sc.time;
        label = `Run +${step}t -> t=${sc.time} (Δ=${sc.delta_count})`;
        break;
      }
      case "run_to_end":
        sc.time = sc.max_time;
        sc.delta_count += 24;
        sc.stop_reason = "finished";
        sc.finished = true;
        vp.t_end = Math.max(vp.t_end, sc.time, 20);
        vp.cursor_primary = sc.time;
        label = `Run to End -> t=${sc.time} (Δ=${sc.delta_count})`;
        break;
      case "stop":
        sc.stop_reason = "paused";
        label = `Paused simulation @ t=${sc.time}`;
        break;
    }
    mockState = {
      ...mockState,
      end_time: Math.max(sc.time, action === "reset" ? 0 : mockState.end_time),
      sim_control: sc,
      ui_state: {
        ...mockState.ui_state,
        viewport: vp,
        revision: mockState.ui_state.revision + 1,
      },
      console: [...mockState.console, { source: "sim", headline: label, detail: "" }],
    };
    notifyMock();
    return structuredClone(mockState);
  },

  async runWhatIf(
    forces: WhatIfForceInput[],
    ticks = 20,
    atTime?: number,
  ): Promise<WhatIfResponse> {
    if (isTauriRuntime()) {
      return invoke<WhatIfResponse>("run_what_if", {
        forces,
        ticks,
        atTime: atTime ?? null,
      });
    }
    if (forces.length === 0) {
      throw new Error("what_if requires at least one signal force");
    }
    const start =
      atTime ??
      (mockState.sim_control.finished
        ? (mockState.ui_state.viewport.cursor_primary ?? 0)
        : mockState.sim_control.time);
    const end = start + Math.max(1, ticks);
    const first = forces[0];
    const isXClear = first.path.includes("stage1_q") && !first.value.toLowerCase().includes("x");
    const changed = isXClear
      ? [
          {
            path: first.path,
            before: "8'hxx",
            after: first.value,
            before_has_x: true,
            after_has_x: false,
          },
          {
            path: "x_origin_pipe.stage2_q",
            before: "8'hxx",
            after: "8'h01",
            before_has_x: true,
            after_has_x: false,
          },
          {
            path: "x_origin_pipe.data_out",
            before: "8'hxx",
            after: "8'h01",
            before_has_x: true,
            after_has_x: false,
          },
        ]
      : [
          {
            path: first.path,
            before: "8'h00",
            after: first.value,
            before_has_x: false,
            after_has_x: first.value.toLowerCase().includes("x"),
          },
        ];
    const resp: WhatIfResponse = {
      start_time: start,
      end_time: end,
      ticks,
      stop_reason: "time_limit",
      under_ai: true,
      rolled_back: true,
      used_probe_time: atTime ?? (mockState.sim_control.finished ? start : null),
      stdout_delta: isXClear ? `what_if probe @ t=${end}: data_out=01\n` : "",
      forces,
      changed_signals: changed,
    };
    mockState = {
      ...mockState,
      console: [
        ...mockState.console,
        {
          source: "what-if",
          headline: `what_if(${forces.map((f) => `${f.path}=${f.value}`).join(", ")}, +${ticks}t @ t=${start}) -> ${changed.length} changed signals (rolled back)`,
          detail: resp.stdout_delta,
        },
      ],
    };
    notifyMock();
    return resp;
  },

  async getSourceFile(path: string): Promise<SourceFilePayload> {
    if (isTauriRuntime()) {
      return invoke<SourceFilePayload>("get_source_file", { path });
    }
    const text =
      DEMO_SOURCES[path] ??
      Object.entries(DEMO_SOURCES).find(([k]) => path.endsWith(k.split("/").pop() ?? ""))?.[1] ??
      `// Source unavailable in preview mode: ${path}\n`;
    return { path, text };
  },

  async checkOllamaStatus(refresh = true): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("check_ollama_status", { refresh });
    }
    mockOllamaStatus = { ...mockOllamaStatus, checked_at_ms: Date.now() };
    for (const h of mockEventListeners) h.onOllamaStatus?.(mockOllamaStatus);
    return structuredClone(mockOllamaStatus);
  },

  async listOllamaModels(refresh = true): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("list_ollama_models", { refresh });
    }
    return this.checkOllamaStatus(refresh);
  },

  async setOllamaModel(model: string | null): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("set_ollama_model", { model: model ?? "" });
    }
    mockCopilotSettings = { ...mockCopilotSettings, selected_model: model };
    mockOllamaStatus = {
      ...mockOllamaStatus,
      selected_model: model,
      active_model: model ?? mockOllamaStatus.coder_model ?? mockOllamaStatus.fast_model,
      checked_at_ms: Date.now(),
    };
    for (const h of mockEventListeners) h.onOllamaStatus?.(structuredClone(mockOllamaStatus));
    return structuredClone(mockOllamaStatus);
  },

  async getCopilotSettings(): Promise<CopilotSettings> {
    if (isTauriRuntime()) {
      return invoke<CopilotSettings>("get_copilot_settings");
    }
    return structuredClone(mockCopilotSettings);
  },

  async setCopilotSettings(partial: Partial<CopilotSettings>): Promise<CopilotSettings> {
    if (isTauriRuntime()) {
      return invoke<CopilotSettings>("set_copilot_settings", partial as Record<string, unknown>);
    }
    mockCopilotSettings = {
      ...mockCopilotSettings,
      ...(partial.mode ? { mode: partial.mode as CopilotMode } : {}),
      ...(partial.keep_alive !== undefined ? { keep_alive: partial.keep_alive } : {}),
      ...(partial.custom_instructions !== undefined
        ? { custom_instructions: partial.custom_instructions }
        : {}),
      ...(partial.selected_model !== undefined ? { selected_model: partial.selected_model } : {}),
    };
    if (partial.selected_model !== undefined) {
      mockOllamaStatus = {
        ...mockOllamaStatus,
        selected_model: partial.selected_model,
        active_model:
          partial.selected_model ?? mockOllamaStatus.coder_model ?? mockOllamaStatus.fast_model,
      };
    }
    return structuredClone(mockCopilotSettings);
  },

  async listThreads(): Promise<CopilotThreadListPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadListPayload>("list_threads");
    }
    return {
      active_thread_id: mockActiveThreadId,
      threads: mockThreads.map((t) => ({
        id: t.id,
        title: t.title,
        turn_count: t.turn_count,
        compaction_count: t.compaction_count,
        message_count: t.messages.length,
        updated_at_ms: Date.now(),
        metrics: t.metrics,
      })),
    };
  },

  async newThread(title?: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("new_thread", { title: title ?? "" });
    }
    const th: CopilotThreadDetailPayload = {
      id: `thread-${++mockThreadSeq}`,
      title: title?.trim() || "New Chat",
      turn_count: 0,
      compaction_count: 0,
      keep_alive: mockCopilotSettings.keep_alive,
      messages: [],
    };
    mockThreads.push(th);
    mockActiveThreadId = th.id;
    return structuredClone(th);
  },

  async switchThread(threadId: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("switch_thread", { thread_id: threadId });
    }
    const found = mockThreads.find((t) => t.id === threadId) ?? mockThreads[0];
    mockActiveThreadId = found.id;
    return structuredClone(found);
  },

  async clearThread(threadId?: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("clear_thread", { thread_id: threadId ?? "" });
    }
    const targetId = threadId || mockActiveThreadId;
    const found = mockThreads.find((t) => t.id === targetId) ?? mockThreads[0];
    found.messages = [];
    found.turn_count = 0;
    found.title = "New Chat";
    found.metrics = undefined;
    return structuredClone(found);
  },

  async compactThread(threadId?: string, model?: string | null): Promise<CopilotCompactResult> {
    if (isTauriRuntime()) {
      return invoke<CopilotCompactResult>("compact_thread", {
        thread_id: threadId ?? "",
        model: model ?? null,
      });
    }
    const targetId = threadId || mockActiveThreadId;
    const found = mockThreads.find((t) => t.id === targetId) ?? mockThreads[0];
    found.compaction_count += 1;
    const metrics = {
      prompt_eval_count: 180,
      prompt_eval_duration_ns: 45_000_000,
      eval_count: 64,
      eval_duration_ns: 120_000_000,
      context_length: 32768,
      context_pct: 4.2,
      prompt_eval_ms: 45,
      kv_cache_likely_hit: true,
      auto_compact_recommended: false,
    };
    found.metrics = metrics;
    return {
      thread_id: found.id,
      compaction_count: found.compaction_count,
      summary: `Compacted conversation into pinned memory block #${found.compaction_count}.`,
      metrics,
    };
  },

  async startOllamaJob(req: StartOllamaJobRequest): Promise<OllamaJobStatus> {
    if (isTauriRuntime()) {
      return invoke<OllamaJobStatus>("start_ollama_job", {
        mode: req.mode,
        copilotMode: req.copilotMode ?? null,
        model: req.model ?? null,
        threadId: req.threadId ?? null,
        question: req.question ?? "",
        signal: req.signal ?? null,
        time: req.time ?? null,
        mentions: req.mentions ?? [],
        includeEvidence: req.includeEvidence ?? false,
      });
    }
    const jobId = `mock-ai-${++mockJobSeq}`;
    mockCancelRequested = false;
    const cls =
      req.mode === "diagnose" || req.includeEvidence
        ? { intent: "x_origin_debug" as PromptIntentKind, usedEvidence: true }
        : classifyMockIntent(req.question ?? "");

    const running: OllamaJobStatus = {
      job_id: jobId,
      status: "running",
      mode: req.mode,
      intent: cls.intent,
      used_evidence: cls.usedEvidence,
      model: cls.usedEvidence ? "qwen2.5-coder:7b (preview)" : "gemma3:12b (preview)",
      headline: cls.usedEvidence ? "Ollama Answer (find_x_origin)" : "Ollama Assistant",
      detail: "",
      partial_text: "",
      citations: [],
      error: null,
      cancelled: false,
      updated_at_ms: Date.now(),
    };
    mockActiveJob = running;
    for (const h of mockEventListeners) h.onOllamaJob?.(structuredClone(running));
    return structuredClone(running);
  },

  async cancelOllamaJob(jobId?: string): Promise<CancelOllamaJobResponse> {
    if (isTauriRuntime()) {
      return invoke<CancelOllamaJobResponse>("cancel_ollama_job", { job_id: jobId ?? null });
    }
    const wasRunning = mockActiveJob?.status === "running";
    mockCancelRequested = true;
    if (mockActiveJob && (!jobId || mockActiveJob.job_id === jobId) && wasRunning) {
      mockActiveJob = {
        ...mockActiveJob,
        status: "cancelled",
        cancelled: true,
        detail: mockActiveJob.partial_text
          ? `${mockActiveJob.partial_text}\n\n[cancelled]`
          : "Ollama request cancelled.",
        updated_at_ms: Date.now(),
      };
      for (const h of mockEventListeners) h.onOllamaJob?.(structuredClone(mockActiveJob));
    }
    return {
      cancelled: wasRunning,
      job_id: mockActiveJob?.job_id ?? jobId ?? "",
      status: mockActiveJob?.status ?? "idle",
    };
  },

  async getOllamaJob(jobId?: string): Promise<OllamaJobStatus> {
    if (isTauriRuntime()) {
      return invoke<OllamaJobStatus>("get_ollama_job", { job_id: jobId ?? null });
    }
    return structuredClone(
      mockActiveJob ?? {
        job_id: "",
        status: "idle",
        mode: "ask",
        intent: "conversational",
        used_evidence: false,
        model: "",
        headline: "",
        detail: "",
        partial_text: "",
        citations: [],
        error: null,
        cancelled: false,
        updated_at_ms: Date.now(),
      },
    );
  },

  async askOllama(
    question: string,
    opts?: { model?: string | null; copilotMode?: CopilotMode; threadId?: string | null; mentions?: string[] },
  ): Promise<OllamaResponsePayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaResponsePayload>("ask_ollama", {
        question,
        model: opts?.model ?? null,
        copilotMode: opts?.copilotMode ?? null,
        threadId: opts?.threadId ?? null,
        mentions: opts?.mentions ?? [],
      });
    }
    const chosenModel = opts?.model ?? mockOllamaStatus.active_model ?? "qwen2.5-coder:7b";
    const cls = classifyMockIntent(question);
    const activeThread = mockThreads.find((t) => t.id === (opts?.threadId ?? mockActiveThreadId)) ?? mockThreads[0];
    const priorTurns = activeThread.turn_count;
    activeThread.turn_count += 1;
    if (activeThread.title === "New Chat") {
      activeThread.title = question.slice(0, 36);
    }
    const metrics = {
      prompt_eval_count: priorTurns > 0 ? 96 : 512,
      prompt_eval_duration_ns: priorTurns > 0 ? 48_000_000 : 210_000_000,
      eval_count: 88,
      eval_duration_ns: 280_000_000,
      context_length: 32768,
      context_pct: Math.min(95, Number((((priorTurns + 1) * 4.5)).toFixed(1))),
      prompt_eval_ms: priorTurns > 0 ? 48 : 210,
      kv_cache_likely_hit: priorTurns > 0,
      auto_compact_recommended: false,
    };
    activeThread.metrics = metrics;

    if (!cls.usedEvidence) {
      const detail =
        "Hi! I'm **svAgent**, the optional local assistant in SV++. Ask any IEEE 1800 SystemVerilog, UPF, CRV, or FC4SC question, or mention `@signal` / `@C1` to inspect deterministic waveforms and X-origins.";
      mockState = {
        ...mockState,
        console: [...mockState.console, { source: "ollama", headline: "Copilot", detail }],
      };
      return {
        job_id: `mock-ai-${++mockJobSeq}`,
        thread_id: activeThread.id,
        intent: cls.intent,
        used_evidence: false,
        cancelled: mockCancelRequested,
        model: chosenModel,
        headline: "Copilot",
        detail,
        citations: [],
        tool_calls: [],
        metrics,
        workspace: structuredClone(mockState),
      };
    }

    const detail = `### X-Origin Root Cause\n**x_origin_pipe.stage1_q** is omitted from reset at demo/x_origin_pipe.sv:6 and propagates to \`stage2_q @ t=25\` (demo/x_origin_pipe.sv:33) and \`data_out @ t=35\` (demo/x_origin_pipe.sv:34).\n\n\`\`\`systemverilog\nif (!rst_n) begin\n  stage1_q <= 8'h00;\nend\n\`\`\``;
    const mockTools = [
      {
        call_id: `call-${mockJobSeq + 1}`,
        tool: "find_x_origin",
        arguments_json: JSON.stringify({ signal: "x_origin_pipe.data_out", time: 35 }),
        ok: true,
        summary: "3 drivers · origin x_origin_pipe.stage1_q @ t=15",
        output_json: JSON.stringify(createMockXOriginEvidence(), null, 2),
        evidence_json: JSON.stringify(createMockXOriginEvidence()),
        proposed_decision: false,
      },
    ];
    mockState = {
      ...mockState,
      console: [...mockState.console, { source: "ollama", headline: "Copilot (find_x_origin)", detail }],
    };
    return {
      job_id: `mock-ai-${++mockJobSeq}`,
      thread_id: activeThread.id,
      intent: cls.intent,
      used_evidence: true,
      cancelled: false,
      model: chosenModel,
      headline: "Copilot (find_x_origin)",
      detail,
      citations: [
        "demo/x_origin_pipe.sv:6",
        "demo/x_origin_pipe.sv:15",
        "demo/x_origin_pipe.sv:33",
        "demo/x_origin_pipe.sv:34",
      ],
      tool_calls: mockTools,
      metrics,
      workspace: structuredClone(mockState),
    };
  },

  async diagnoseOllama(signal?: string, time?: number): Promise<OllamaResponsePayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaResponsePayload>("diagnose_ollama", {
        signal: signal ?? null,
        time: time ?? null,
      });
    }
    const target = signal ?? "x_origin_pipe.data_out";
    const detail = `Model: qwen2.5-coder:7b (preview) | Confidence: high\nRoot Cause: Uninitialized register stage1_q omitted from reset branch (demo/x_origin_pipe.sv:6, demo/x_origin_pipe.sv:15)\nExplanation: At t=${time ?? 35}, ${target} samples X from stage2_q (demo/x_origin_pipe.sv:33).\nRecommended Fix: Reset stage1_q <= 8'h00 when !rst_n at demo/x_origin_pipe.sv:15.`;
    return {
      job_id: `mock-ai-${++mockJobSeq}`,
      intent: "x_origin_debug",
      used_evidence: true,
      cancelled: false,
      model: "qwen2.5-coder:7b (preview)",
      headline: `Diagnosis (${target})`,
      detail,
      citations: ["demo/x_origin_pipe.sv:6", "demo/x_origin_pipe.sv:15", "demo/x_origin_pipe.sv:33"],
      workspace: structuredClone(mockState),
    };
  },

  async subscribeStudioEvents(handlers: StudioEventHandlers): Promise<UnlistenFn> {
    if (isTauriRuntime()) {
      return connectLiveEventStream(handlers);
    }
    handlers.onTransportChange?.("mock");
    mockEventListeners.add(handlers);
    return () => {
      mockEventListeners.delete(handlers);
    };
  },

  async subscribeUiState(onEvent: (state: UiState) => void): Promise<UnlistenFn> {
    if (isTauriRuntime()) {
      return connectLiveEventStream({ onUiState: onEvent });
    }
    mockListeners.add(onEvent);
    return () => {
      mockListeners.delete(onEvent);
    };
  },

  // --- Feature Panels & Interactive Debug RPCs ---

  async getCoverage(): Promise<CoverageReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<CoverageReportPayload>("/rpc/coverage");
    }
    return structuredClone(buildMockCoverage());
  },

  async getPower(): Promise<PowerReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<PowerReportPayload>("/rpc/power");
    }
    return structuredClone(buildMockPower());
  },

  async getAssertions(): Promise<AssertionsReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<AssertionsReportPayload>("/rpc/assertions");
    }
    return structuredClone(buildMockAssertions());
  },

  async getDiagnostics(): Promise<DiagnosticsReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<DiagnosticsReportPayload>("/rpc/diagnostics");
    }
    return structuredClone(buildMockDiagnostics());
  },

  async forceSignal(path: string, value: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/force", { path, value });
    }
    const simTime = mockState.sim_control.time;
    const existing = mockActiveForces.find((f) => f.path === path);
    if (existing) {
      existing.value = value;
      existing.kind = "force";
      existing.applied_at_time = simTime;
    } else {
      mockActiveForces.push({ path, value, kind: "force", applied_at_time: simTime });
    }
    mockState = {
      ...mockState,
      sim_control: { ...mockState.sim_control, forced_count: mockActiveForces.length },
      console: [
        ...mockState.console,
        { source: "debug", headline: `force ${path} = ${value}`, detail: `@ t=${simTime}` },
      ],
    };
    notifyMock();
    return {
      ok: true,
      path,
      value,
      kind: "force",
      active_forces: structuredClone(mockActiveForces),
      sim_time: simTime,
    };
  },

  async releaseSignal(path: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/release", { path });
    }
    const simTime = mockState.sim_control.time;
    mockActiveForces = mockActiveForces.filter((f) => f.path !== path);
    mockState = {
      ...mockState,
      sim_control: { ...mockState.sim_control, forced_count: mockActiveForces.length },
      console: [
        ...mockState.console,
        { source: "debug", headline: `release ${path}`, detail: `@ t=${simTime}` },
      ],
    };
    notifyMock();
    return {
      ok: true,
      path,
      kind: "release",
      active_forces: structuredClone(mockActiveForces),
      sim_time: simTime,
    };
  },

  async depositSignal(path: string, value: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/deposit", { path, value });
    }
    const simTime = mockState.sim_control.time;
    mockState = {
      ...mockState,
      console: [
        ...mockState.console,
        { source: "debug", headline: `deposit ${path} = ${value}`, detail: `@ t=${simTime}` },
      ],
    };
    notifyMock();
    return {
      ok: true,
      path,
      value,
      kind: "deposit",
      active_forces: structuredClone(mockActiveForces),
      sim_time: simTime,
    };
  },

  async listBreakpoints(): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints");
    }
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  async addBreakpoint(bp: {
    kind: BreakpointKind;
    file?: string;
    line?: number;
    signal?: string;
    condition_value?: string;
    time?: number;
  }): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", { op: "add", ...bp });
    }
    const entry: BreakpointEntry = {
      id: ++mockBreakpointSeq,
      kind: bp.kind,
      enabled: true,
      file: bp.file ?? null,
      line: bp.line ?? null,
      signal: bp.signal ?? null,
      condition_value: bp.condition_value ?? null,
      time: bp.time ?? null,
      hit_count: 0,
    };
    mockBreakpoints = [...mockBreakpoints, entry];
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  async toggleBreakpoint(id: number, enabled?: boolean): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", {
        op: "toggle",
        id,
        enabled,
      });
    }
    mockBreakpoints = mockBreakpoints.map((b) =>
      b.id === id ? { ...b, enabled: enabled ?? !b.enabled } : b,
    );
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  async deleteBreakpoint(id: number): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", { op: "delete", id });
    }
    mockBreakpoints = mockBreakpoints.filter((b) => b.id !== id);
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  async reloadWorkspace(): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("reload_workspace", {});
    }
    // Preserve watched signals and cursors in mock mode
    const prevWatched = [...mockState.ui_state.watched_signals];
    const prevVp = { ...mockState.ui_state.viewport };
    const demoKey = (mockState.demo_key ?? "x-origin") as DemoKey;
    const fresh = createMockWorkspace(demoKey);
    fresh.ui_state.watched_signals = prevWatched.length ? prevWatched : fresh.ui_state.watched_signals;
    fresh.ui_state.viewport = prevVp;
    fresh.ui_state.revision = mockState.ui_state.revision + 1;
    mockState = fresh;
    notifyMock();
    return structuredClone(mockState);
  },

  async traceActiveLoads(signal: string, time?: number): Promise<ActiveLoadsPayload> {
    if (isTauriRuntime()) {
      return invoke<ActiveLoadsPayload>("trace_active_loads", {
        signal,
        ...(time !== undefined ? { time } : {}),
      });
    }
    const qTime = time ?? mockState.ui_state.viewport.cursor_primary ?? mockState.end_time;
    const allSigs = mockState.scopes.flatMap((sc) => sc.signals);
    const idx = allSigs.findIndex((s) => s.path === signal);
    const nextSig = idx >= 0 && idx + 1 < allSigs.length ? allSigs[idx + 1] : null;
    const loads = nextSig
      ? [
          {
            signal: nextSig.path,
            width: nextSig.width,
            process_kind: "always_ff",
            source_loc: mockState.source_path ? `${mockState.source_path}:18` : "demo/x_origin_pipe.sv:18",
            self_feedback: false,
            value: "8'hXX",
            has_x: true,
            has_z: false,
            last_change_time: qTime,
          },
        ]
      : [];
    return {
      schema: "svpp.loads/1",
      signal,
      query_time: qTime,
      source_value: "8'hXX",
      count: loads.length,
      loads,
    };
  },

  async sendWcp(command: Record<string, unknown>): Promise<Record<string, unknown>> {
    if (isTauriRuntime()) {
      return invokeEndpoint<Record<string, unknown>>("/api/wcp", command);
    }
    return { type: "response", ok: true, command: String(command.command ?? "noop") };
  },

  async simRewind(time: number): Promise<RewindResponse> {
    if (isTauriRuntime()) {
      return invoke<RewindResponse>("sim_rewind", { time });
    }
    const clamped = Math.max(0, Math.min(Math.round(time), mockState.end_time));
    mockState = {
      ...mockState,
      sim_control: { ...mockState.sim_control, time: clamped },
      ui_state: {
        ...mockState.ui_state,
        revision: mockState.ui_state.revision + 1,
        viewport: { ...mockState.ui_state.viewport, cursor_primary: clamped },
      },
    };
    notifyMock();
    return {
      schema: "svpp.rewind/1",
      target_time: clamped,
      restored_checkpoint_time: 0,
      used_snapshot: true,
      current_time: clamped,
      checkpoints_available: 2,
    };
  },

  async getDiffOverlay(): Promise<DiffOverlayPayload> {
    if (isTauriRuntime()) {
      return invoke<DiffOverlayPayload>("get_diff_overlay", {});
    }
    return {
      schema: "svpp.diff_overlay/1",
      ref_label: "",
      mismatch_count: 0,
      first_divergence_time: null,
      spans: [],
    };
  },

  async clearDiffOverlay(): Promise<DiffOverlayPayload> {
    if (isTauriRuntime()) {
      return invoke<DiffOverlayPayload>("clear_diff_overlay", {});
    }
    return {
      schema: "svpp.diff_overlay/1",
      ref_label: "",
      mismatch_count: 0,
      first_divergence_time: null,
      spans: [],
    };
  },

  async getUvmReport(): Promise<UvmReportPayload> {
    if (isTauriRuntime()) {
      return invoke<UvmReportPayload>("get_uvm_report", {});
    }
    const qTime = mockState.ui_state.viewport.cursor_primary ?? mockState.end_time;
    const components = mockState.scopes.map((sc) => ({
      name: sc.scope.split(".").pop() ?? sc.scope,
      path: sc.scope,
      role: "dut_module",
      signal_count: sc.signals.length,
      ports: sc.signals.slice(0, 4).map((s) => s.name),
      connected: true,
    }));
    const ral_registers = mockState.scopes
      .flatMap((sc) => sc.signals.map((s) => ({ sc, s })))
      .filter(({ s }) => s.width >= 2)
      .map(({ sc, s }, idx) => ({
        block: sc.scope.split(".").pop() ?? sc.scope,
        name: s.name,
        signal_path: s.path,
        offset: `0x${(idx * 4).toString(16).toUpperCase().padStart(4, "0")}`,
        access: "RW",
        width: s.width,
        desired: s.has_x ? `${s.width}'h0` : s.value_at_c1,
        mirrored: s.has_x ? `${s.width}'h0` : s.value_at_c1,
        hardware: s.value_at_c1,
        mismatch: s.has_x,
        last_access_time: qTime,
      }));
    return {
      schema: "svpp.uvm/1",
      query_time: qTime,
      has_uvm_classes: false,
      components,
      objections: [
        {
          component: components[0]?.path ?? "uvm_test_top",
          phase: "run_phase",
          action: "raise",
          time: 0,
          count: 1,
          loc: `${mockState.source_path ?? "top.sv"}:1`,
        },
        {
          component: components[0]?.path ?? "uvm_test_top",
          phase: "run_phase",
          action: "drop",
          time: mockState.end_time,
          count: 0,
          loc: `${mockState.source_path ?? "top.sv"}:1`,
        },
      ],
      ral_registers,
    };
  },

  async verifyRtlPatch(
    path: string,
    source: string,
    maxTime?: number,
  ): Promise<VerifyPatchReceipt> {
    if (isTauriRuntime()) {
      return invoke<VerifyPatchReceipt>("verify_rtl_patch", {
        path,
        source,
        ...(maxTime !== undefined ? { maxTime } : {}),
      });
    }
    const hasSyntaxError = /\bsyntax_error\b|;;/.test(source) || !/\bmodule\b/.test(source);
    return {
      schema: "svpp.verify_patch/1",
      path: path || mockState.source_path || "patched.sv",
      verdict: hasSyntaxError ? "FAIL" : "PASS",
      compile_ok: !hasSyntaxError,
      compile_errors: hasSyntaxError ? [`${path || "patched.sv"}:1: syntax error in candidate patch`] : [],
      assertions_passed: hasSyntaxError ? 0 : 1,
      assertions_failed: 0,
      x_signals_before: 2,
      x_signals_after: hasSyntaxError ? 2 : 0,
      x_eliminated: !hasSyntaxError,
      end_time: hasSyntaxError ? 0 : mockState.end_time,
      diff_count: hasSyntaxError ? 0 : 1,
      summary: hasSyntaxError
        ? "FAIL: 1 compile error(s)"
        : `PASS: compiled & simulated to t=${mockState.end_time} (X: 2->0, SVA fail: 0, diffs: 1)`,
    };
  },
};
