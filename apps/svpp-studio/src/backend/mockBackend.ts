/**
 * Stateful deterministic in-memory mock backend for browser preview and Vitest.
 *
 * Used whenever the SV++ UI runs outside a live native C++23 host
 * (`WKWebView` / `WebKitGTK` / `--web`). Provides full parity for workspace
 * navigation, simulation stepping, What-If probes, force/deposit/release,
 * breakpoints, source tracing, verification panels, and mock `svAgent` threads.
 */

import {
  createMockWaveformWindow,
  createMockWorkspace,
  createMockXOriginEvidence,
  DEMO_SOURCES,
} from "../mockData";
import {
  buildMockActiveLoads,
  buildMockEmptyDiffOverlay,
  buildMockUvmReport,
  buildMockVerifyPatchReceipt,
} from "./mockAnalysis";
import {
  buildMockAssertions,
  buildMockCoverage,
  buildMockDiagnostics,
  buildMockPower,
  classifyMockIntent,
  createDefaultMockBreakpoints,
  createDefaultMockCopilotSettings,
  createDefaultMockOllamaStatus,
  createDefaultMockThreads,
} from "./mockFixtures";
import type { StudioEventHandlers, UnlistenFn } from "./rpcTransport";
import type {
  ActiveForceEntry,
  ActiveLoadsPayload,
  AssertionsReportPayload,
  BreakpointEntry,
  BreakpointKind,
  BreakpointsResponse,
  CancelOllamaJobResponse,
  CodeTraceAction,
  CodeTraceHit,
  CodeTraceResult,
  CopilotCompactResult,
  CopilotMode,
  CopilotSettings,
  CopilotThreadDetailPayload,
  CopilotThreadListPayload,
  CoverageReportPayload,
  DeltaCyclesPayload,
  DemoKey,
  DiagnosticsReportPayload,
  DiffOverlayPayload,
  EvidencePacket,
  ForceActionResponse,
  OllamaJobStatus,
  OllamaResponsePayload,
  OllamaStatusPayload,
  PowerReportPayload,
  PromptIntentKind,
  RewindResponse,
  SimControlAction,
  SourceFilePayload,
  SourceOutlinePayload,
  StartOllamaJobRequest,
  UiState,
  UvmReportPayload,
  VerifyPatchReceipt,
  WaveformWindowPayload,
  WhatIfForceInput,
  WhatIfResponse,
  WorkspaceSummary,
} from "../types";

// Stateful in-memory mock controller used outside live host (browser preview / Vitest).
let mockState: WorkspaceSummary = createMockWorkspace("x-origin");
const mockListeners = new Set<(state: UiState) => void>();
const mockEventListeners = new Set<StudioEventHandlers>();
let mockJobSeq = 0;
let mockActiveJob: OllamaJobStatus | null = null;
let mockCancelRequested = false;
let mockActiveForces: ActiveForceEntry[] = [];
let mockBreakpointSeq = 2;
let mockBreakpoints: BreakpointEntry[] = createDefaultMockBreakpoints();
let mockOllamaStatus: OllamaStatusPayload = createDefaultMockOllamaStatus();
let mockCopilotSettings: CopilotSettings = createDefaultMockCopilotSettings();
let mockThreadSeq = 1;
let mockThreads: CopilotThreadDetailPayload[] = createDefaultMockThreads();
let mockActiveThreadId = "thread-1";

// Preview accepts common literal shapes only. Live requests always go to the
// simulator for four-state parsing and signedness and width checks.
function checkPreviewSignal(path: string, value?: string): void {
  if (!mockState.sim_control.available) {
    throw new Error("Signal changes require a live simulator.");
  }
  if (!mockState.scopes.some((scope) => scope.signals.some((signal) => signal.path === path))) {
    throw new Error(`Unknown signal '${path}'.`);
  }
  if (value === undefined) return;
  const simple = /^(?:[+-]?\d+|0x[0-9a-f]+|[xz]|'[01xz?])$/i;
  const based =
    /^(?:[1-9]\d*)?'s?(?:b[01xz?][01xz?_]*|o[0-7xz?][0-7xz?_]*|d\d[\d_]*|h[0-9a-fxz?][0-9a-fxz?_]*)$/i;
  if (!simple.test(value) && !based.test(value)) {
    throw new Error("Invalid signal literal for preview.");
  }
}

function notifyMock(): void {
  for (const cb of mockListeners) cb(mockState.ui_state);
  for (const h of mockEventListeners) h.onUiState?.(mockState.ui_state);
}

/**
 * Resets the in-memory preview/test mock backend to a clean demo workspace.
 *
 * @param demo - Demo scenario to load (`"x-origin"`, `"counter"`, or `"tristate"`).
 */
export function resetMockBackend(demo: DemoKey = "x-origin"): void {
  mockState = createMockWorkspace(demo);
  mockJobSeq = 0;
  mockActiveJob = null;
  mockCancelRequested = false;
  mockOllamaStatus = createDefaultMockOllamaStatus();
  mockCopilotSettings = createDefaultMockCopilotSettings();
  mockThreadSeq = 1;
  mockThreads = createDefaultMockThreads();
  mockActiveThreadId = "thread-1";
  mockActiveForces = [];
  mockBreakpointSeq = 2;
  mockBreakpoints = createDefaultMockBreakpoints();
}

/**
 * Applies a UI control command directly to the in-memory mock workspace and
 * notifies all subscribed mock listeners.
 *
 * @param cmd - Action payload matching the host `ui_control` schema.
 * @returns Updated {@link UiState} snapshot.
 */
export function applyMockUiCommand(cmd: Record<string, unknown>): UiState {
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

/**
 * Deterministic in-memory mock implementation backing {@link backend} when
 * running outside a native C++23 SV++ host.
 */
export const mockBackend = {
  getWorkspaceSummary(): WorkspaceSummary {
    return structuredClone({
      ...mockState,
      ollama_status: mockOllamaStatus,
      ai_job: mockActiveJob,
      ai_busy: mockActiveJob?.status === "running",
    });
  },

  loadDemo(demo: DemoKey): WorkspaceSummary {
    mockActiveForces = [];
    mockState = createMockWorkspace(demo);
    notifyMock();
    return structuredClone(mockState);
  },

  loadFile(path: string, maxTime?: number): WorkspaceSummary {
    mockActiveForces = [];
    mockState = {
      ...mockState,
      sim_control: {
        ...mockState.sim_control,
        forced_count: 0,
        available: !/\.(vcd|fst)$/i.test(path),
      },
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

  openFolder(path: string, maxTime?: number): WorkspaceSummary {
    mockActiveForces = [];
    mockState = {
      ...mockState,
      sim_control: { ...mockState.sim_control, forced_count: 0, available: true },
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

  getUiState(): UiState {
    return structuredClone(mockState.ui_state);
  },

  getWaveformWindow(): WaveformWindowPayload {
    return createMockWaveformWindow(mockState);
  },

  getDeltaCycles(time?: number, signals?: string[]): DeltaCyclesPayload {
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

  runInspectState(query: string, time: number): EvidencePacket {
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

  runActiveDriverCone(signal: string, time: number, maxDepth = 6): EvidencePacket {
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
              {
                loc: "demo/x_origin_pipe.sv:27",
                kind: "if",
                condition: "!rst_n",
                evaluated: "1'b0",
                taken: false,
              },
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
              {
                loc: "demo/x_origin_pipe.sv:27",
                kind: "if",
                condition: "!rst_n",
                evaluated: "1'b0",
                taken: false,
              },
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
              {
                loc: "demo/x_origin_pipe.sv:15",
                kind: "if",
                condition: "!rst_n",
                evaluated: "1'b1",
                taken: true,
              },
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

  runFindXOrigin(): EvidencePacket {
    const pkt = createMockXOriginEvidence();
    mockState = {
      ...mockState,
      last_evidence: pkt,
      focused_source: { file: "demo/x_origin_pipe.sv", line: 6 },
    };
    notifyMock();
    return pkt;
  },

  runWaveWindow(signals: string[], tStart: number, tEnd: number): EvidencePacket {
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

  runDiffTraces(): EvidencePacket {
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

  simControl(action: SimControlAction, ticks?: number): WorkspaceSummary {
    const sc = { ...mockState.sim_control };
    const vp = { ...mockState.ui_state.viewport };
    let label = "";
    switch (action) {
      case "reset":
        mockActiveForces = [];
        sc.forced_count = 0;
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

  runWhatIf(forces: WhatIfForceInput[], ticks = 20, atTime?: number): WhatIfResponse {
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

  getSourceFile(path: string): SourceFilePayload {
    const text =
      DEMO_SOURCES[path] ??
      Object.entries(DEMO_SOURCES).find(([k]) => path.endsWith(k.split("/").pop() ?? ""))?.[1] ??
      `// Source unavailable in preview mode: ${path}\n`;
    return { path, text };
  },

  checkOllamaStatus(): OllamaStatusPayload {
    mockOllamaStatus = { ...mockOllamaStatus, checked_at_ms: Date.now() };
    for (const h of mockEventListeners) h.onOllamaStatus?.(mockOllamaStatus);
    return structuredClone(mockOllamaStatus);
  },

  setOllamaModel(model: string | null): OllamaStatusPayload {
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

  getCopilotSettings(): CopilotSettings {
    return structuredClone(mockCopilotSettings);
  },

  setCopilotSettings(partial: Partial<CopilotSettings>): CopilotSettings {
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

  listThreads(): CopilotThreadListPayload {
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

  newThread(title?: string): CopilotThreadDetailPayload {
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

  switchThread(threadId: string): CopilotThreadDetailPayload {
    const found = mockThreads.find((t) => t.id === threadId) ?? mockThreads[0];
    mockActiveThreadId = found.id;
    return structuredClone(found);
  },

  clearThread(threadId?: string): CopilotThreadDetailPayload {
    const targetId = threadId || mockActiveThreadId;
    const found = mockThreads.find((t) => t.id === targetId) ?? mockThreads[0];
    found.messages = [];
    found.turn_count = 0;
    found.title = "New Chat";
    found.metrics = undefined;
    return structuredClone(found);
  },

  compactThread(threadId?: string): CopilotCompactResult {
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

  startOllamaJob(req: StartOllamaJobRequest): OllamaJobStatus {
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

  cancelOllamaJob(jobId?: string): CancelOllamaJobResponse {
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

  getOllamaJob(): OllamaJobStatus {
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

  askOllama(
    question: string,
    opts?: { model?: string | null; copilotMode?: CopilotMode; threadId?: string | null; mentions?: string[] },
  ): OllamaResponsePayload {
    const chosenModel = opts?.model ?? mockOllamaStatus.active_model ?? "qwen2.5-coder:7b";
    const cls = classifyMockIntent(question);
    const activeThread =
      mockThreads.find((t) => t.id === (opts?.threadId ?? mockActiveThreadId)) ?? mockThreads[0];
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
      context_pct: Math.min(95, Number(((priorTurns + 1) * 4.5).toFixed(1))),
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
      console: [
        ...mockState.console,
        { source: "ollama", headline: "Copilot (find_x_origin)", detail },
      ],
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

  diagnoseOllama(signal?: string, time?: number): OllamaResponsePayload {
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
      citations: [
        "demo/x_origin_pipe.sv:6",
        "demo/x_origin_pipe.sv:15",
        "demo/x_origin_pipe.sv:33",
      ],
      workspace: structuredClone(mockState),
    };
  },

  subscribeStudioEvents(handlers: StudioEventHandlers): UnlistenFn {
    handlers.onTransportChange?.("mock");
    mockEventListeners.add(handlers);
    return () => {
      mockEventListeners.delete(handlers);
    };
  },

  subscribeUiState(onEvent: (state: UiState) => void): UnlistenFn {
    mockListeners.add(onEvent);
    return () => {
      mockListeners.delete(onEvent);
    };
  },

  getCoverage(): CoverageReportPayload {
    return structuredClone(buildMockCoverage(mockState.title));
  },

  getPower(): PowerReportPayload {
    return structuredClone(buildMockPower());
  },

  getAssertions(): AssertionsReportPayload {
    return structuredClone(buildMockAssertions());
  },

  getDiagnostics(): DiagnosticsReportPayload {
    return structuredClone(buildMockDiagnostics());
  },

  forceSignal(path: string, value: string): ForceActionResponse {
    checkPreviewSignal(path, value);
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

  releaseSignal(path: string): ForceActionResponse {
    checkPreviewSignal(path);
    if (!mockActiveForces.some((f) => f.path === path)) {
      throw new Error(`'${path}' has no active force.`);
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

  depositSignal(path: string, value: string): ForceActionResponse {
    checkPreviewSignal(path, value);
    if (mockActiveForces.some((f) => f.path === path)) {
      throw new Error(`Release '${path}' before depositing a value.`);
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

  listBreakpoints(): BreakpointsResponse {
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  addBreakpoint(bp: {
    kind: BreakpointKind;
    file?: string;
    line?: number;
    signal?: string;
    condition_value?: string;
    time?: number;
  }): BreakpointsResponse {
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

  toggleBreakpoint(id: number, enabled?: boolean): BreakpointsResponse {
    mockBreakpoints = mockBreakpoints.map((b) =>
      b.id === id ? { ...b, enabled: enabled ?? !b.enabled } : b,
    );
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  deleteBreakpoint(id: number): BreakpointsResponse {
    mockBreakpoints = mockBreakpoints.filter((b) => b.id !== id);
    return { breakpoints: structuredClone(mockBreakpoints) };
  },

  reloadWorkspace(): WorkspaceSummary {
    mockActiveForces = [];
    const prevWatched = [...mockState.ui_state.watched_signals];
    const prevVp = { ...mockState.ui_state.viewport };
    const demoKey = (mockState.demo_key ?? "x-origin") as DemoKey;
    const fresh = createMockWorkspace(demoKey);
    fresh.ui_state.watched_signals = prevWatched.length
      ? prevWatched
      : fresh.ui_state.watched_signals;
    fresh.ui_state.viewport = prevVp;
    fresh.ui_state.revision = mockState.ui_state.revision + 1;
    mockState = fresh;
    notifyMock();
    return structuredClone(mockState);
  },

  traceActiveLoads(signal: string, time?: number): ActiveLoadsPayload {
    return buildMockActiveLoads(mockState, signal, time);
  },

  simRewind(time: number): RewindResponse {
    mockActiveForces = [];
    const clamped = Math.max(0, Math.min(Math.round(time), mockState.end_time));
    mockState = {
      ...mockState,
      sim_control: { ...mockState.sim_control, time: clamped, forced_count: 0 },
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
      used_snapshot: false,
      current_time: clamped,
      checkpoints_available: 2,
    };
  },

  getDiffOverlay(): DiffOverlayPayload {
    return buildMockEmptyDiffOverlay();
  },

  clearDiffOverlay(): DiffOverlayPayload {
    return buildMockEmptyDiffOverlay();
  },

  getUvmReport(): UvmReportPayload {
    return buildMockUvmReport(mockState);
  },

  verifyRtlPatch(path: string, source: string): VerifyPatchReceipt {
    return buildMockVerifyPatchReceipt(mockState, path, source);
  },

  getSourceOutline(): SourceOutlinePayload {
    const files = mockState.source_files.map((fp) => {
      const demo = mockState.demo_key ?? "x-origin";
      const text = DEMO_SOURCES[demo] ?? "";
      const lines = text.split(/\r?\n/);
      const modLine = lines.findIndex((l) => /^\s*(module|interface|package)\s+(\w+)/.test(l));
      const modMatch =
        modLine >= 0 ? lines[modLine].match(/^\s*(module|interface|package)\s+(\w+)/) : null;
      const sigs = mockState.scopes
        .flatMap((sc) => sc.signals)
        .map((s) => {
          const short = s.path.split(".").pop() ?? s.path;
          const idx = lines.findIndex((ln) => new RegExp(`\\b${short}\\b`).test(ln));
          return { name: short, direction: "internal", line: idx >= 0 ? idx + 1 : 1 };
        });
      const baseName = fp.split(/[\\/]/).pop() ?? fp;
      return {
        path: fp,
        name: baseName,
        dir: fp.includes("/") ? (fp.split("/").slice(-2, -1)[0] ?? "") : "",
        line_count: lines.length,
        units: modMatch
          ? [
              {
                kind: modMatch[1],
                name: modMatch[2],
                line: modLine + 1,
                end_line: lines.length,
                instance_scopes: mockState.scopes.map((sc) => sc.scope),
                signals: sigs,
              },
            ]
          : [],
      };
    });
    return {
      schema: "svpp.source_outline/1",
      attached_root: null,
      files,
      scope_bindings: {},
    };
  },

  traceCodeSymbol(params: {
    action: CodeTraceAction;
    symbol: string;
    file?: string | null;
    line?: number;
    time?: number;
  }): CodeTraceResult {
    const qTime = params.time ?? mockState.ui_state.viewport.cursor_primary ?? mockState.end_time;
    const allSigs = mockState.scopes.flatMap((sc) => sc.signals);
    const short = params.symbol.split(".").pop() ?? params.symbol;
    const matched =
      allSigs.find((s) => s.path === params.symbol) ??
      allSigs.find((s) => s.path.endsWith(`.${short}`)) ??
      null;
    const file = params.file ?? mockState.source_files[0] ?? "demo/x_origin_pipe.sv";
    const demo = mockState.demo_key ?? "x-origin";
    const lines = (DEMO_SOURCES[demo] ?? "").split(/\r?\n/);
    const declIdx = lines.findIndex((ln) => new RegExp(`\\b${short}\\b`).test(ln));
    const declaration: CodeTraceHit | null =
      declIdx >= 0
        ? {
            kind: "declaration",
            signal: matched?.path ?? params.symbol,
            target_signal: matched?.path ?? params.symbol,
            process_kind: "internal",
            file,
            line: declIdx + 1,
            snippet: lines[declIdx].trim(),
            value: matched?.value_at_c1 ?? "",
            last_change_time: qTime,
            has_x: matched?.has_x ?? false,
            has_z: matched?.has_z ?? false,
          }
        : null;
    const hits: CodeTraceHit[] = [];
    if (params.action === "declaration") {
      if (declaration) hits.push(declaration);
    } else if (params.action === "loads") {
      const loads = buildMockActiveLoads(mockState, matched?.path ?? params.symbol, qTime);
      for (const l of loads.loads) {
        const colon = l.source_loc.lastIndexOf(":");
        const lf = colon > 0 ? l.source_loc.slice(0, colon) : file;
        const ln = colon > 0 ? Number.parseInt(l.source_loc.slice(colon + 1), 10) || 1 : 1;
        hits.push({
          kind: "load",
          signal: matched?.path ?? params.symbol,
          target_signal: l.signal,
          process_kind: l.process_kind,
          file: lf,
          line: ln,
          snippet: lines[ln - 1]?.trim() ?? l.signal,
          value: l.value,
          last_change_time: l.last_change_time,
          has_x: l.has_x,
          has_z: l.has_z,
        });
      }
    } else {
      lines.forEach((ln, idx) => {
        if (new RegExp(`\\b${short}\\b\\s*(<=|=)`).test(ln) && !/==/.test(ln)) {
          hits.push({
            kind: "driver",
            signal: matched?.path ?? params.symbol,
            target_signal: matched?.path ?? params.symbol,
            process_kind: "always",
            file,
            line: idx + 1,
            snippet: ln.trim(),
            value: matched?.value_at_c1 ?? "",
            last_change_time: qTime,
            has_x: matched?.has_x ?? false,
            has_z: matched?.has_z ?? false,
          });
        }
      });
    }
    return {
      schema: "svpp.code_trace/1",
      action: params.action,
      symbol: params.symbol,
      resolved_signal: matched?.path ?? null,
      value_at_time: matched?.value_at_c1 ?? "",
      query_time: qTime,
      count: hits.length,
      declaration,
      hits,
    };
  },
};
