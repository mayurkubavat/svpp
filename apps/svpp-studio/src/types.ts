// Core TypeScript types matching `svpp-studio` pure-C++23 host RPCs,
// `svpp.ui_state/1`, and `svpp.evidence/1` payloads.

import type { ThemeId } from "./themes";

export type Radix = "hex" | "bin" | "dec" | "signed";
export type LayoutPreset = "debug" | "wave-source" | "full";
export type ThemeMode = ThemeId;
export type DemoKey = "x-origin" | "counter" | "tristate";

export interface UiViewport {
  t_start: number;
  t_end: number;
  cursor_primary: number | null;
  cursor_secondary: number | null;
}

export interface UiAnnotation {
  id: number;
  time: number;
  signal_path: string | null;
  label: string;
  severity: "info" | "warning" | "error";
}

export interface DecisionOption {
  id: string;
  label: string;
  description: string;
}

export type DecisionStatus =
  | { state: "pending" }
  | { state: "resolved"; option_id: string; note: string | null }
  | { state: "dismissed" };

export interface UiDecision {
  id: number;
  title: string;
  summary: string;
  options: DecisionOption[];
  status: DecisionStatus;
}

export interface UiState {
  schema: "svpp.ui_state/1";
  revision: number;
  active_panel: string;
  session_id: string | null;
  viewport: UiViewport;
  watched_signals: string[];
  highlighted_cone: string[];
  selected_scope: string | null;
  annotations: UiAnnotation[];
  decisions: UiDecision[];
}

export interface WaveSegment {
  t_start: number;
  t_end: number;
  value: string;
  hex: string;
  bin: string;
  dec: string | null;
  signed_dec: string | null;
  bit4: "0" | "1" | "X" | "Z" | null;
  has_x: boolean;
  has_z: boolean;
  forced: boolean;
}

export interface SignalTraceRow {
  path: string;
  scope: string;
  name: string;
  width: number;
  signed: boolean;
  in_cone: boolean;
  value_at_c1: string;
  hex_at_c1: string;
  bin_at_c1: string;
  dec_at_c1: string | null;
  signed_dec_at_c1: string | null;
  has_x_at_c1: boolean;
  has_z_at_c1: boolean;
  transitions: number;
  segments: WaveSegment[];
}

export interface WaveformWindowPayload {
  t_start: number;
  t_end: number;
  end_time: number;
  cursor_primary: number | null;
  cursor_secondary: number | null;
  rows: SignalTraceRow[];
}

export interface SourceFocus {
  file: string;
  line: number;
}

export interface SignalSummary {
  path: string;
  name: string;
  scope: string;
  width: number;
  signed: boolean;
  value_at_c1: string;
  has_x: boolean;
  has_z: boolean;
  watched: boolean;
  in_cone: boolean;
}

export interface ScopeNode {
  scope: string;
  signals: SignalSummary[];
}

export interface ConsoleEntry {
  source: string;
  headline: string;
  detail: string;
}

export interface PacketBranchOutcome {
  loc: string | null;
  kind: string;
  condition: string;
  evaluated: string;
  taken: boolean;
}

export interface DriverConeNode {
  depth: number;
  path: string;
  time: number;
  delta: number;
  value: string;
  has_x: boolean;
  has_z: boolean;
  forced: boolean;
  source: string;
  process: string | null;
  stmt_id: number | null;
  loc: string | null;
  branches: PacketBranchOutcome[];
  upstream: string[];
}

export interface ActiveDriverConePayload {
  target: string;
  query_time: number;
  max_depth: number;
  cone_hash: string;
  root_causes: string[];
  chain: DriverConeNode[];
}

export interface XOriginStep {
  depth: number;
  signal: string;
  time: number;
  delta: number;
  value: string;
  has_x: boolean;
  has_z: boolean;
  process: string | null;
  stmt_id: number | null;
  loc: string | null;
  branches: PacketBranchOutcome[];
  x_inputs: string[];
}

export interface FindXOriginPayload {
  target: string;
  query_time: number;
  found: boolean;
  target_value: string;
  origin_signal: string | null;
  origin_time: number | null;
  origin_delta: number | null;
  origin_value: string | null;
  injection_kind: string | null;
  origin_process: string | null;
  origin_stmt_id: number | null;
  origin_loc: string | null;
  origin_branches: PacketBranchOutcome[];
  chain: XOriginStep[];
}

export interface DivergenceEntry {
  time: number;
  ref_signal: string;
  dut_signal: string;
  ref_value: string;
  dut_value: string;
  kind?: string;
}

export interface XGuardViolation {
  time: number;
  ref_signal: string;
  dut_signal: string;
  dut_value: string;
}

export interface DiffTracesPayload {
  equivalent: boolean;
  t_div: number | null;
  compared_ports: number;
  divergences: DivergenceEntry[];
  x_guard_violations: XGuardViolation[];
  local_causal_cone: DriverConeNode[];
}

export interface EvidencePacket {
  schema: "svpp.evidence/1";
  kind:
    | "inspect_state"
    | "active_driver_cone"
    | "find_x_origin"
    | "query_wave_window"
    | "diff_traces";
  status: string;
  token_estimate: number;
  max_tokens: number;
  truncated: boolean;
  warnings?: string[];
  payload: Record<string, unknown>;
}

export type SimControlAction =
  | "reset"
  | "step_delta"
  | "step_time"
  | "run_ticks"
  | "run_to_end";

export interface SimControlStatus {
  available: boolean;
  time: number;
  delta_count: number;
  stop_reason: string;
  finished: boolean;
  max_time: number;
  backend: string;
  under_ai: boolean;
  forced_count: number;
}

export interface McpBridgeStatus {
  enabled: boolean;
  dir: string | null;
  commands_processed: number;
  last_command: string | null;
}

export interface WhatIfForceInput {
  path: string;
  value: string;
}

export interface WhatIfSignalDiff {
  path: string;
  before: string;
  after: string;
  before_has_x: boolean;
  after_has_x: boolean;
}

export interface WhatIfResponse {
  start_time: number;
  end_time: number;
  ticks: number;
  stop_reason: string;
  under_ai: boolean;
  rolled_back: boolean;
  used_probe_time: number | null;
  stdout_delta: string;
  forces: WhatIfForceInput[];
  changed_signals: WhatIfSignalDiff[];
}

export interface WorkspaceSummary {
  title: string;
  demo_key: string | null;
  source_path: string | null;
  end_time: number;
  signal_count: number;
  driver_port: number | null;
  mcp_bridge: McpBridgeStatus;
  sim_control: SimControlStatus;
  mcp_decision_ids: number[];
  ollama_url: string;
  ai_busy: boolean;
  sim_stdout: string;
  focused_source: SourceFocus | null;
  source_files: string[];
  scopes: ScopeNode[];
  console: ConsoleEntry[];
  ui_state: UiState;
  last_evidence: EvidencePacket | null;
}

export interface SourceFilePayload {
  path: string;
  text: string;
}

export interface OllamaResponsePayload {
  model: string;
  headline: string;
  detail: string;
  citations: string[];
  workspace: WorkspaceSummary;
}

export interface CopilotMessage {
  id: string;
  role: "user" | "assistant" | "error";
  headline: string;
  detail: string;
  model?: string;
  citations: string[];
}
