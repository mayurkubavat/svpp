// Unified backend transport:
// - Tauri 2 native runtime (`invoke` + live `svrun://ui-state` events)
// - SEP-1865 MCP App iframe (`mcpBridge`)
// - Stateful deterministic browser / Vitest fallback (`mockData`)

import { invoke } from "@tauri-apps/api/core";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import { isMcpAppSurface, mcpBridge } from "./mcpApp";
import {
  createMockWaveformWindow,
  createMockWorkspace,
  createMockXOriginEvidence,
  DEMO_SOURCES,
} from "./mockData";
import type {
  DemoKey,
  EvidencePacket,
  OllamaResponsePayload,
  SourceFilePayload,
  UiState,
  WaveformWindowPayload,
  WorkspaceSummary,
} from "./types";

export const isTauriRuntime = (): boolean =>
  typeof window !== "undefined" && "__TAURI_INTERNALS__" in window;

// Stateful in-memory mock controller used outside Tauri (browser preview / Vitest).
let mockState: WorkspaceSummary = createMockWorkspace("x-origin");
const mockListeners = new Set<(state: UiState) => void>();

function notifyMock() {
  for (const cb of mockListeners) cb(mockState.ui_state);
}

export function resetMockBackend(demo: DemoKey = "x-origin"): void {
  mockState = createMockWorkspace(demo);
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
    return structuredClone(mockState);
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
      schema: "svrun.evidence/1",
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
      schema: "svrun.evidence/1",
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
      schema: "svrun.evidence/1",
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
      schema: "svrun.evidence/1",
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

  async askOllama(question: string): Promise<OllamaResponsePayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaResponsePayload>("ask_ollama", { question });
    }
    const detail = `Grounded in svrun.evidence/1: x_origin_pipe.stage1_q is left uninitialized during !rst_n at demo/x_origin_pipe.sv:6 and propagates into stage2_q at demo/x_origin_pipe.sv:33 and data_out at demo/x_origin_pipe.sv:34. Add \`stage1_q <= 8'h00;\` inside the reset branch at demo/x_origin_pipe.sv:15.`;
    mockState = {
      ...mockState,
      console: [...mockState.console, { source: "ollama", headline: "Ollama Answer (find_x_origin)", detail }],
    };
    return {
      model: "gemma3:4b (preview)",
      headline: "Ollama Answer (find_x_origin)",
      detail,
      citations: ["demo/x_origin_pipe.sv:6", "demo/x_origin_pipe.sv:15", "demo/x_origin_pipe.sv:33", "demo/x_origin_pipe.sv:34"],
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
    const detail = `Model: gemma3:4b (preview) | Confidence: high\nRoot Cause: Uninitialized register stage1_q omitted from reset branch (demo/x_origin_pipe.sv:6, demo/x_origin_pipe.sv:15)\nExplanation: At t=${time ?? 35}, ${target} samples X from stage2_q (demo/x_origin_pipe.sv:33).\nRecommended Fix: Reset stage1_q <= 8'h00 when !rst_n at demo/x_origin_pipe.sv:15.`;
    return {
      model: "gemma3:4b (preview)",
      headline: `Diagnosis (${target})`,
      detail,
      citations: ["demo/x_origin_pipe.sv:6", "demo/x_origin_pipe.sv:15", "demo/x_origin_pipe.sv:33"],
      workspace: structuredClone(mockState),
    };
  },

  async subscribeUiState(onEvent: (state: UiState) => void): Promise<UnlistenFn> {
    if (isTauriRuntime()) {
      return listen<UiState>("svrun://ui-state", (evt) => {
        onEvent(evt.payload);
      });
    }
    mockListeners.add(onEvent);
    return () => {
      mockListeners.delete(onEvent);
    };
  },
};
