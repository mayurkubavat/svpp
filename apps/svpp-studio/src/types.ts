// Core TypeScript types matching `svpp-studio` pure-C++23 host RPCs,
// `svpp.ui_state/1`, `svpp.evidence/1` (flat C++23 & nested), and `/ui/events` SSE payloads.

import type { ThemeId } from "./themes";

/** Numeric or text radix used to format multi-bit vectors in `svWave` and `svTree`. */
export type Radix = "hex" | "bin" | "dec" | "signed" | "oct" | "ascii";
/** Dockview multi-pane layout preset identifier. */
export type LayoutPreset = "debug" | "wave-source" | "full" | "wide-wave" | "uvm" | "signoff" | "whatif";
/** Top-level verification focus mode controlling active rail views and presets. */
export type FocusMode = "debug" | "uvm" | "signoff" | "whatif";
/** Alias for {@link ThemeId} representing the active workbench color theme. */
export type ThemeMode = ThemeId;
/** Identifier for one of the bundled runnable SystemVerilog demos. */
export type DemoKey = "x-origin" | "counter" | "tristate";
/** Active host-to-UI event transport mode. */
export type SseTransportMode = "sse" | "polling" | "mock";

/** Rendering style for a signal trace row (`digital`, stepped `analog`, or interpolated `analog_linear`). */
export type TraceDisplayMode = "digital" | "analog" | "analog_linear";
/** Row height preset for a waveform trace. */
export type TraceRowHeight = "compact" | "normal" | "tall";
/** Identifier of a built-in value decoder plugin selectable per signal trace. */
export type TraceDecoderId = "none" | "fsm_enum" | "axi4_resp" | "apb_phase" | "riscv_rv32i" | "fixed_q8";
/** Semantic color override preset for signal traces, groups, and markers. */
export type TraceColorPreset =
  | "default"
  | "indigo"
  | "emerald"
  | "amber"
  | "rose"
  | "cyan"
  | "violet";

/** Per-signal display configuration persisted in `.svppw` and `.svpp-session` layouts. */
export interface TraceSignalConfig {
  radix?: Radix;
  color?: TraceColorPreset;
  displayMode?: TraceDisplayMode;
  rowHeight?: TraceRowHeight;
  decoder?: TraceDecoderId;
  groupId?: string | null;
}

/** Named collapsible (optionally nested) group of waveform signals. */
export interface TraceGroup {
  id: string;
  name: string;
  collapsed: boolean;
  parentId?: string | null;
  color?: TraceColorPreset;
}

/** Named, color-coded timestamp marker displayed on the `svWave` ruler and canvas. */
export interface WaveMarker {
  id: string;
  label: string;
  time: number;
  color: TraceColorPreset;
  note?: string;
}

/** Visual connector geometry for a signal-to-signal timing relation arrow. */
export type WaveRelationStyle = "spline" | "ortho" | "straight" | "span";

/** Directed signal-to-signal timing or causal arrow rendered on the `svWave` canvas. */
export interface WaveRelation {
  id: string;
  fromSignal: string;
  fromTime: number;
  toSignal: string;
  toTime: number;
  style?: WaveRelationStyle;
  label?: string;
  color?: TraceColorPreset;
  source?: "manual" | "causal" | "mcp";
}

/** Collapsed idle time interval folded into a `≈` break on the waveform timeline. */
export interface WaveTimeFold {
  id: string;
  tStart: number;
  tEnd: number;
  label?: string;
}

/** Reference clock signal configuration for cycle-index rulers and edge arrows. */
export interface RefClockConfig {
  signal: string;
  edge?: "posedge" | "negedge";
  showEdgeArrows?: boolean;
  showCycleRuler?: boolean;
}

/** Incremental or full timing-diagram overlay patch pushed from the host or MCP. */
export interface WaveDiagramPatch {
  op?: "merge" | "replace" | "clear";
  signals?: string[];
  groups?: TraceGroup[];
  removeGroups?: string[];
  signalConfigs?: Record<string, TraceSignalConfig>;
  relations?: WaveRelation[];
  removeRelations?: string[];
  timeFolds?: WaveTimeFold[];
  removeTimeFolds?: string[];
  refClock?: RefClockConfig | null;
  markers?: WaveMarker[];
  removeMarkers?: string[];
  showCausalArrows?: boolean;
  radix?: Radix;
  viewport?: UiViewport;
}

/** Optional IEEE 1800 timescale exponent, precision step, and label fields. */
export interface TimescaleFields {
  timeunit_exp?: number;
  timeprecision_exp?: number;
  time_precision_step?: number;
  time_unit_label?: string;
  timescale_str?: string;
}

/** Single zero-time delta-cycle signal transition record. */
export interface DeltaCycleEntry {
  path: string;
  width: number;
  time: number;
  delta: number;
  value: string;
  hex: string;
  has_x: boolean;
  has_z: boolean;
  forced: boolean;
  source_loc: string | null;
}

/** Response payload listing delta-cycle transitions at a queried simulation time. */
export interface DeltaCyclesPayload extends TimescaleFields {
  time: number;
  total: number;
  transitions: DeltaCycleEntry[];
}

/** Serializable `.svppw` waveform layout document (`svpp.wave_layout/1`). */
export interface SvppwLayout {
  schema: "svpp.wave_layout/1";
  version: 1;
  signals: string[];
  groups: TraceGroup[];
  signalConfigs: Record<string, TraceSignalConfig>;
  expandedBuses: string[];
  markers?: WaveMarker[];
  relations?: WaveRelation[];
  timeFolds?: WaveTimeFold[];
  refClock?: RefClockConfig | null;
  showCausalArrows?: boolean;
  radix?: Radix;
  viewport?: UiViewport;
}

/** Canonical `.svpp-session` workbench session interchange schema (`svpp.session/1`). */
export interface SvppSessionFile {
  schema: "svpp.session/1";
  version: 1;
  source_path: string | null;
  demo_key: string | null;
  signals: string[];
  groups: TraceGroup[];
  signalConfigs: Record<string, TraceSignalConfig>;
  expandedBuses: string[];
  markers: WaveMarker[];
  radix?: Radix;
  viewport?: UiViewport;
  theme?: ThemeMode;
  layoutPreset?: LayoutPreset;
  showSvaOverlay?: boolean;
  showUpfOverlay?: boolean;
}

/** Waveform Control Protocol (WCP v0) per-signal color update event. */
export interface WcpSignalColorEvent {
  signal: string;
  color: string;
}

/** Downstream signal load driven by a queried source signal at a given time. */
export interface ActiveLoadEntry {
  signal: string;
  width: number;
  process_kind: string;
  source_loc: string;
  self_feedback: boolean;
  value: string;
  has_x: boolean;
  has_z: boolean;
  last_change_time: number;
}

/** Fan-out query payload (`svpp.loads/1`) listing active downstream loads. */
export interface ActiveLoadsPayload {
  schema: "svpp.loads/1";
  signal: string;
  query_time: number;
  source_value: string;
  count: number;
  loads: ActiveLoadEntry[];
}

/** Time span where reference and DUT signal values diverge in `svDiff`. */
export interface DiffMismatchSpan {
  signal: string;
  t_start: number;
  t_end: number;
  ref_value: string;
  dut_value: string;
  classification: string;
}

/** Waveform mismatch overlay payload (`svpp.diff_overlay/1`) for `svDiff`. */
export interface DiffOverlayPayload {
  schema: "svpp.diff_overlay/1";
  ref_label: string;
  mismatch_count: number;
  first_divergence_time: number | null;
  spans: DiffMismatchSpan[];
}

/** Result of a simulator rewind / reverse-debug operation (`svpp.rewind/1`). */
export interface RewindResponse {
  schema: "svpp.rewind/1";
  target_time: number;
  restored_checkpoint_time: number;
  used_snapshot: boolean;
  current_time: number;
  checkpoints_available: number;
}

/** Summary of a single UVM 1.2 component or elaborated DUT module in `svUVM`. */
export interface UvmComponentSummary {
  name: string;
  path: string;
  role: string;
  signal_count: number;
  ports: string[];
  connected: boolean;
}

/** Single UVM phase objection raise/drop event recorded during simulation. */
export interface UvmObjectionEvent {
  component: string;
  phase: string;
  action: string;
  time: number;
  count: number;
  loc: string;
}

/** Snapshot of a UVM RAL register comparing desired, mirrored, and hardware values. */
export interface UvmRalRegister {
  block: string;
  name: string;
  signal_path: string;
  offset: string;
  access: string;
  width: number;
  desired: string;
  mirrored: string;
  hardware: string;
  mismatch: boolean;
  last_access_time: number;
}

/** Complete UVM 1.2 topology, objection ledger, and RAL report (`svpp.uvm/1`). */
export interface UvmReportPayload {
  available?: boolean;
  schema: "svpp.uvm/1";
  query_time: number;
  has_uvm_classes: boolean;
  components: UvmComponentSummary[];
  objections: UvmObjectionEvent[];
  ral_registers: UvmRalRegister[];
}

// Historical receipts report a baseline comparison even when the submitted design
// had no matching tests. Read them for compatibility without displaying a verified fix.
interface LegacyPatchReceipt {
  schema: "svpp.verify_patch/1";
  path: string;
  verdict: "PASS" | "FAIL";
  compile_ok: boolean;
  compile_errors: string[];
  assertions_passed: number;
  assertions_failed: number;
  x_signals_before: number;
  x_signals_after: number;
  x_eliminated: boolean;
  end_time: number;
  diff_count: number;
  summary: string;
}

/** Result receipt (`svpp.verify_patch/2`) for an isolated candidate RTL snippet check. */
export interface SnippetReceipt {
  schema: "svpp.verify_patch/2";
  path: string;
  scope: "snippet";
  verified: false;
  verdict: "FAIL" | "UNVERIFIED";
  reason: "compile_error" | "runtime_error" | "check_failed" | "time_limit"
    | "interrupted" | "no_checks" | "snippet_only" | "preview";
  compile_ok: boolean | null;
  compile_errors: string[];
  assertions_passed?: number;
  assertions_failed?: number;
  error_count?: number;
  fatal_count?: number;
  end_time?: number;
  hit_time_limit?: boolean;
  stopped_externally?: boolean;
  summary: string;
}

/** Union of legacy and v2 RTL patch verification receipts. */
export type VerifyPatchReceipt = LegacyPatchReceipt | SnippetReceipt;

/** Intent classification guiding whether `svAgent` invokes deterministic simulator evidence. */
export type PromptIntentKind =
  | "conversational"
  | "general_sv"
  | "signal_debug"
  | "x_origin_debug"
  | "driver_cone_debug"
  | "diff_triage"
  | "pending";

/** Synchronized waveform time window and primary/secondary cursor timestamps. */
export interface UiViewport {
  t_start: number;
  t_end: number;
  cursor_primary: number | null;
  cursor_secondary: number | null;
}

/** Severity-tagged timeline annotation chip synchronized via `UiState`. */
export interface UiAnnotation {
  id: number;
  time: number;
  signal_path: string | null;
  label: string;
  severity: "info" | "warning" | "error";
}

/** Selectable option presented in a Human-in-the-Loop (HITL) decision card. */
export interface DecisionOption {
  id: string;
  label: string;
  description: string;
}

/** Lifecycle state of a HITL decision (`pending`, `resolved`, or `dismissed`). */
export type DecisionStatus =
  | { state: "pending" }
  | { state: "resolved"; option_id: string; note: string | null }
  | { state: "dismissed" };

/** Structured Human-in-the-Loop decision proposed to the verification engineer. */
export interface UiDecision {
  id: number;
  title: string;
  summary: string;
  options: DecisionOption[];
  status: DecisionStatus;
}

/** Host-synchronized workbench UI state (`svpp.ui_state/1`). */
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

/** Constant-value 4-state interval `[t_start, t_end]` for a waveform signal. */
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

/** Single watched signal row with cursor-C1 values and time-bounded segments. */
export interface SignalTraceRow {
  path: string;
  scope: string;
  name: string;
  width: number;
  signed: boolean;
  is_real?: boolean;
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

/** Complete waveform window query response painted by `svWave`. */
export interface WaveformWindowPayload extends TimescaleFields {
  t_start: number;
  t_end: number;
  end_time: number;
  cursor_primary: number | null;
  cursor_secondary: number | null;
  rows: SignalTraceRow[];
  delta_cycles?: DeltaCycleEntry[];
}

/** Active file path and 1-based line number focused in `svSource`. */
export interface SourceFocus {
  file: string;
  line: number;
}

/** Summary metadata and cursor-C1 value for a signal shown in `svTree`. */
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

/** Elaborated hierarchy scope and its directly owned signals. */
export interface ScopeNode {
  scope: string;
  signals: SignalSummary[];
}

/** Structured activity log entry rendered in `svConsole`. */
export interface ConsoleEntry {
  source: string;
  headline: string;
  detail: string;
}

/** Evaluated RTL `if`/`case` branch predicate recorded inside an evidence packet. */
export interface PacketBranchOutcome {
  loc: string | null;
  line?: number;
  col?: number;
  kind: string;
  condition: string;
  evaluated: string;
  taken: boolean;
  arm_index?: number;
  time?: number;
  delta?: number;
}

/** Single hop in a nested `active_driver_cone` evidence chain. */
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

/** Single hop in a flat native C++23 `svpp.evidence/1` cone array. */
export interface FlatConeNode {
  signal: string;
  path?: string;
  depth: number;
  value: string;
  last_change_time: number;
  time?: number;
  delta?: number;
  source_loc?: string | null;
  loc?: string | null;
  inputs?: string[];
  branches?: PacketBranchOutcome[];
  power_domain?: string;
  power_cause?: string;
}

/** Signal entry in a flat native C++23 `inspect_state` evidence packet. */
export interface FlatInspectSignal {
  path: string;
  width: number;
  value: string;
  hex?: string;
  has_x: boolean;
  has_z: boolean;
  xz_bit_count?: number;
  xz_bits?: number[];
  forced?: boolean;
  sample_time?: number;
}

/** Sampled transition series in a flat native C++23 `query_wave_window` packet. */
export interface FlatWaveSeries {
  path: string;
  width: number;
  total_transitions: number;
  samples: { time: number; delta: number; value: string; has_x: boolean }[];
}

/** Mismatch entry in a flat native C++23 `diff_traces` evidence packet. */
export interface FlatTraceDiffEntry {
  path: string;
  time: number;
  lhs: string;
  rhs: string;
  classification: string;
}

/** Nested payload schema for Seam 2 (`active_driver_cone`) evidence packets. */
export interface ActiveDriverConePayload {
  target: string;
  query_time: number;
  max_depth: number;
  cone_hash: string;
  root_causes: string[];
  chain: DriverConeNode[];
}

/** Single causal step in a nested Seam 3 (`find_x_origin`) propagation chain. */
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

/** Nested payload schema for Seam 3 (`find_x_origin`) evidence packets. */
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

/** Signal value divergence record comparing reference and DUT traces. */
export interface DivergenceEntry {
  time: number;
  ref_signal: string;
  dut_signal: string;
  ref_value: string;
  dut_value: string;
  kind?: string;
}

/** 4-state X/Z value crossing an SV-to-SystemC 2-state boundary. */
export interface XGuardViolation {
  time: number;
  ref_signal: string;
  dut_signal: string;
  dut_value: string;
}

/** Normalized Seam 5 (`diff_traces`) trace equivalence and divergence report. */
export interface DiffTracesPayload {
  equivalent: boolean;
  t_div: number | null;
  compared_ports: number;
  divergences: DivergenceEntry[];
  x_guard_violations: XGuardViolation[];
  local_causal_cone: DriverConeNode[];
}

/** Canonical bounded evidence packet (`svpp.evidence/1`) emitted by all 5 query seams. */
export interface EvidencePacket {
  schema: "svpp.evidence/1";
  kind:
    | "inspect_state"
    | "active_driver_cone"
    | "find_x_origin"
    | "query_wave_window"
    | "diff_traces";
  status?: string;
  token_estimate?: number;
  max_tokens?: number;
  truncated: boolean;
  warnings?: string[];
  payload?: Record<string, unknown>;
  // Native C++23 `WaveDb::EvidencePacket::ToJson()` flat schema fields:
  query_time?: number;
  query?: string;
  summary?: string;
  compaction_stage?: number;
  total_matched?: number;
  signals?: FlatInspectSignal[];
  cone?: FlatConeNode[];
  x_origin_signal?: string;
  x_origin_time?: number;
  x_origin_loc?: string;
  x_origin_power_domain?: string;
  x_origin_power_event?: string;
  x_origin_power_detail?: string;
  series?: FlatWaveSeries[];
  first_divergence_time?: number;
  diffs?: FlatTraceDiffEntry[];
}

/** Supported interactive simulator execution control actions. */
export type SimControlAction =
  | "reset"
  | "step_delta"
  | "step_time"
  | "run_ticks"
  | "run_to_end"
  | "stop";

/** Live simulator execution state, timestamp, delta count, and active force count. */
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
  active_forces?: ActiveForceEntry[];
}

/** Status of the live atomic MCP file-mailbox bridge. */
export interface McpBridgeStatus {
  enabled: boolean;
  dir: string | null;
  commands_processed: number;
  last_command: string | null;
}

/** Capabilities advertised by a locally installed Ollama model. */
export interface OllamaModelCapabilities {
  tools: boolean;
  chat: boolean;
  vision: boolean;
  vision_only_warning: boolean;
}

/** Metadata for a locally installed Ollama model shown in the `svAgent` picker. */
export interface OllamaModelInfo {
  name: string;
  size_bytes: number;
  parameter_size: string;
  quantization: string;
  family: string;
  loaded_in_vram: boolean;
  context_length: number;
  capabilities: OllamaModelCapabilities;
}

/** Loopback Ollama health and model discovery payload. */
export interface OllamaStatusPayload {
  checked: boolean;
  reachable: boolean;
  url: string;
  host: string;
  port: number;
  models: string[];
  model_infos?: OllamaModelInfo[];
  fast_model: string | null;
  coder_model: string | null;
  selected_model?: string | null;
  active_model: string | null;
  error: string | null;
  checked_at_ms: number;
}

/** Token throughput, context window utilization, and KV-cache metrics for a chat turn. */
export interface ChatMetricsPayload {
  prompt_eval_count: number;
  prompt_eval_duration_ns: number;
  eval_count: number;
  eval_duration_ns: number;
  context_length: number;
  context_pct: number;
  prompt_eval_ms: number;
  kv_cache_likely_hit: boolean;
  auto_compact_recommended: boolean;
}

/** Record of an evidence tool call invoked by `svAgent` during a response. */
export interface CopilotToolCallRecord {
  call_id: string;
  tool: string;
  arguments_json: string;
  status: "running" | "done" | "error";
  ok: boolean;
  summary: string;
  output_json: string;
  evidence_json?: string | null;
  proposed_decision?: boolean;
}

/** Operating mode of `svAgent` (`"agent"` with evidence tools vs. `"ask"` Q&A). */
export type CopilotMode = "agent" | "ask";

/** Persisted settings governing `svAgent` behavior and model selection. */
export interface CopilotSettings {
  mode: CopilotMode;
  keep_alive: string;
  custom_instructions: string;
  selected_model: string | null;
}

/** Summary metadata for a single `svAgent` conversation thread. */
export interface CopilotThreadSummary {
  id: string;
  title: string;
  turn_count: number;
  compaction_count: number;
  message_count: number;
  updated_at_ms: number;
  metrics?: ChatMetricsPayload;
}

/** Active thread identifier and summary list returned by `list_threads`. */
export interface CopilotThreadListPayload {
  active_thread_id: string;
  threads: CopilotThreadSummary[];
}

/** Full message history and settings for a single `svAgent` thread. */
export interface CopilotThreadDetailPayload {
  id: string;
  title: string;
  turn_count: number;
  compaction_count: number;
  keep_alive: string;
  metrics?: ChatMetricsPayload;
  messages: {
    id: string;
    job_id?: string;
    role: "user" | "assistant" | "error";
    headline: string;
    detail: string;
    model?: string;
    intent?: PromptIntentKind;
    used_evidence?: boolean;
    cancelled?: boolean;
    citations?: string[];
    tool_calls?: Omit<CopilotToolCallRecord, "status">[];
  }[];
}

/** Summary returned after compacting an `svAgent` conversation thread. */
export interface CopilotCompactResult {
  thread_id: string;
  compaction_count: number;
  summary: string;
  metrics: ChatMetricsPayload;
}

/** Streaming SSE event emitted when `svAgent` begins invoking a simulator tool. */
export interface CopilotToolStartEvent {
  job_id: string;
  thread_id: string;
  call_id: string;
  tool: string;
  arguments_json: string;
}

/** Streaming SSE event emitted when an `svAgent` tool call finishes. */
export interface CopilotToolDoneEvent {
  job_id: string;
  thread_id: string;
  call_id: string;
  tool: string;
  ok: boolean;
  summary: string;
  output_json: string;
  evidence_json: string | null;
  citations: string[];
  proposed_decision: boolean;
}

/** Streaming SSE token delta emitted during `svAgent` generation. */
export interface CopilotTokenEvent {
  job_id: string;
  thread_id: string;
  delta: string;
  accumulated_len: number;
}

/** Streaming SSE error event emitted when an `svAgent` job fails. */
export interface CopilotErrorEvent {
  job_id: string;
  thread_id: string;
  error: string;
}

/** Execution lifecycle state of a background Ollama job. */
export type OllamaJobState = "idle" | "running" | "completed" | "cancelled" | "error";

/** Full status snapshot of a background streaming Ollama job. */
export interface OllamaJobStatus {
  job_id: string;
  thread_id?: string;
  status: OllamaJobState;
  mode: "ask" | "diagnose";
  intent: PromptIntentKind;
  used_evidence: boolean;
  model: string;
  headline: string;
  detail: string;
  partial_text: string;
  citations: string[];
  tool_calls?: Omit<CopilotToolCallRecord, "status">[];
  metrics?: ChatMetricsPayload;
  tools_fallback_used?: boolean;
  error: string | null;
  cancelled: boolean;
  updated_at_ms: number;
}

/** Legacy streaming chunk delta event emitted for a running Ollama job. */
export interface OllamaChunkEvent {
  job_id: string;
  thread_id?: string;
  delta: string;
  accumulated_len: number;
}

/** Request payload passed to `start_ollama_job` to launch an `svAgent` turn. */
export interface StartOllamaJobRequest {
  mode: "ask" | "diagnose";
  copilotMode?: CopilotMode;
  model?: string | null;
  threadId?: string | null;
  question?: string;
  signal?: string | null;
  time?: number | null;
  mentions?: string[];
  includeEvidence?: boolean;
}

/** Response returned when cancelling an active Ollama job. */
export interface CancelOllamaJobResponse {
  cancelled: boolean;
  job_id: string;
  status: OllamaJobState;
}

/** Single `(signalPath, 4-state literal)` force specification for a What-If probe. */
export interface WhatIfForceInput {
  path: string;
  value: string;
}

/** Before/after signal state diff produced by a counterfactual What-If probe. */
export interface WhatIfSignalDiff {
  path: string;
  before: string;
  after: string;
  before_has_x: boolean;
  after_has_x: boolean;
}

/** Complete response from a zero-side-effect rolled-back What-If simulation probe. */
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

/** Top-level workspace snapshot returned by the SV++ host on load and refresh. */
export interface WorkspaceSummary extends TimescaleFields {
  title: string;
  demo_key: string | null;
  source_path: string | null;
  end_time: number;
  signal_count: number;
  assertions_passed?: number;
  assertions_failed?: number;
  assertions_covered?: number;
  driver_port: number | null;
  mcp_bridge: McpBridgeStatus;
  sim_control: SimControlStatus;
  mcp_decision_ids: number[];
  ollama_url: string;
  ai_busy: boolean;
  ollama_status?: OllamaStatusPayload;
  ai_job?: OllamaJobStatus | null;
  sim_stdout: string;
  focused_source: SourceFocus | null;
  source_files: string[];
  source_revision?: number;
  scopes: ScopeNode[];
  console: ConsoleEntry[];
  ui_state: UiState;
  last_evidence: EvidencePacket | null;
}

/** Source file path and UTF-8 text returned by `get_source_file`. */
export interface SourceFilePayload {
  path: string;
  text: string;
}

/** Synchronous response payload returned by `ask_ollama` and `diagnose_ollama`. */
export interface OllamaResponsePayload {
  job_id?: string;
  thread_id?: string;
  intent?: PromptIntentKind;
  used_evidence?: boolean;
  cancelled?: boolean;
  tools_fallback_used?: boolean;
  model: string;
  headline: string;
  detail: string;
  citations: string[];
  tool_calls?: Omit<CopilotToolCallRecord, "status">[];
  metrics?: ChatMetricsPayload;
  workspace: WorkspaceSummary;
}

/** Rendered chat message bubble displayed inside `ProposalsCopilot` (`svAgent`). */
export interface CopilotMessage {
  id: string;
  jobId?: string;
  threadId?: string;
  role: "user" | "assistant" | "error";
  headline: string;
  detail: string;
  model?: string;
  intent?: PromptIntentKind;
  usedEvidence?: boolean;
  streaming?: boolean;
  cancelled?: boolean;
  toolsFallbackUsed?: boolean;
  citations: string[];
  toolCalls?: CopilotToolCallRecord[];
  metrics?: ChatMetricsPayload;
  verifyReceipt?: VerifyPatchReceipt | null;
}

// =============================================================================
// Dedicated Feature Panels & Interactive Debug Contracts (v1.0.0)
// =============================================================================

/** Hit count and goal summary for a single functional coverage bin. */
export interface CoverageBinSummary {
  name: string;
  hits: number;
  goal: number;
  pct: number;
  illegal?: boolean;
}

/** Percentage and bin breakdown for a single functional coverpoint. */
export interface CoverpointSummary {
  name: string;
  pct: number;
  bins: CoverageBinSummary[];
}

/** Covered/total tuple summary for a functional cross coverage item. */
export interface CoverCrossSummary {
  name: string;
  pct: number;
  covered: number;
  total: number;
}

/** Sample count, coverpoints, and crosses for a SystemVerilog covergroup. */
export interface CovergroupSummary {
  name: string;
  pct: number;
  samples: number;
  coverpoints: CoverpointSummary[];
  crosses: CoverCrossSummary[];
}

/** Covered/total count and percentage for one RTL code coverage category. */
export interface CodeCoverageMetric {
  covered: number;
  total: number;
  pct: number | null;
}

/** Complete RTL code + functional coverage report rendered in `svCov`. */
export interface CoverageReportPayload {
  source?: "simulation" | "waveform";
  overall_pct: number | null;
  functional_pct: number | null;
  code_coverage: {
    line: CodeCoverageMetric;
    branch: CodeCoverageMetric;
    toggle: CodeCoverageMetric;
    fsm: CodeCoverageMetric;
  };
  covergroups: CovergroupSummary[];
  ucis_available: boolean;
  ucis_xml_preview?: string;
}

/** Runtime power state and isolation/retention metadata for one UPF domain. */
export interface PowerDomainSummary {
  name: string;
  scope: string | null;
  state: string;
  supply_net: string | null;
  voltage: string | null;
  isolation_strategy: string | null;
  retention_strategy: string | null;
  corrupted_signals: number;
}

/** Static or runtime IEEE 1801 UPF power-intent lint finding. */
export interface PowerLintFinding {
  id: string;
  severity: "error" | "warning" | "info";
  code: string;
  domain: string;
  message: string;
  loc?: string | null;
}

/** Timestamped Power State Table (PST) transition record. */
export interface PowerTransitionEntry {
  time: number;
  from_state: string;
  to_state: string;
}

/** Complete IEEE 1801 UPF 3.1 power telemetry payload rendered in `svPower`. */
export interface PowerReportPayload {
  available?: boolean;
  lint_available?: boolean;
  upf_version: string;
  active_pst_state: string | null;
  domains: PowerDomainSummary[];
  lint_findings: PowerLintFinding[];
  transitions: PowerTransitionEntry[];
}

/** Evaluation outcome classification for an SVA assertion or cover property. */
export type AssertionStatusKind = "PASS" | "FAIL" | "VACUOUS" | "COVERED" | "DISABLED" | "UNEVALUATED";

/** Summary counts and first-hit/fail timestamps for one SVA directive. */
export interface AssertionSummary {
  id: string;
  label: string;
  kind: "assert" | "assume" | "cover";
  status: AssertionStatusKind;
  pass_count: number;
  fail_count: number;
  vacuous_count: number;
  cover_count: number;
  first_fail_time: number | null;
  first_hit_time: number | null;
  loc: string | null;
  message: string;
}

/** Aggregated SVA assertion and cover report rendered in `svAssert`. */
export interface AssertionsReportPayload {
  status?: AssertionStatusKind;
  unevaluated?: number;
  passed: number;
  failed: number;
  vacuous: number;
  covered: number;
  items: AssertionSummary[];
}

/** Single compiler/elaboration error, warning, or note diagnostic item. */
export interface DiagnosticItem {
  id: string;
  code: string;
  severity: "error" | "warning" | "note";
  message: string;
  file: string;
  line: number;
  col: number;
  snippet: string;
  caret_len?: number;
}

/** Complete diagnostics report rendered in `svDiag`. */
export interface DiagnosticsReportPayload {
  error_count: number;
  warning_count: number;
  items: DiagnosticItem[];
}

/** Active sticky `force` or `deposit` entry tracked on the live simulator. */
export interface ActiveForceEntry {
  path: string;
  value: string;
  kind: "force" | "deposit";
  applied_at_time: number | null;
}

/** Confirmation payload returned after a live `force`, `deposit`, or `release` RPC. */
export interface ForceActionResponse {
  ok: boolean;
  path: string;
  value?: string;
  kind: "force" | "release" | "deposit";
  active_forces: ActiveForceEntry[];
  sim_time: number;
}

/** Supported live simulator breakpoint trigger kinds. */
export type BreakpointKind = "line" | "signal" | "time";

/** Single configured line, signal-watch, or simulation-time breakpoint. */
export interface BreakpointEntry {
  id: number;
  kind: BreakpointKind;
  enabled: boolean;
  file?: string | null;
  line?: number | null;
  signal?: string | null;
  condition_value?: string | null;
  time?: number | null;
  hit_count: number;
}

/** Response payload returning the current list of simulator breakpoints. */
export interface BreakpointsResponse {
  breakpoints: BreakpointEntry[];
}

/** Signal declaration outline entry used by the `svSource` code browser. */
export interface SourceOutlineSignal {
  name: string;
  direction: string;
  line: number;
}

/** Parsed module/interface/package unit entry in a source outline. */
export interface SourceOutlineUnit {
  kind: string;
  name: string;
  line: number;
  end_line: number;
  instance_scopes: string[];
  signals: SourceOutlineSignal[];
}

/** Parsed outline metadata for one workspace SystemVerilog source file. */
export interface SourceOutlineFile {
  path: string;
  name: string;
  dir: string;
  line_count: number;
  units: SourceOutlineUnit[];
}

/** Mapping from an elaborated instance scope path to its declaring RTL unit. */
export interface SourceOutlineScopeBinding {
  unit_name: string;
  unit_kind: string;
  file: string;
  line: number;
}

/** Complete multi-file source outline payload (`svpp.source_outline/1`). */
export interface SourceOutlinePayload {
  schema: "svpp.source_outline/1";
  attached_root: string | null;
  files: SourceOutlineFile[];
  scope_bindings: Record<string, SourceOutlineScopeBinding>;
}

/** Symbol cross-probing query mode in `svSource`. */
export type CodeTraceAction = "drivers" | "loads" | "declaration";

/** Single source location hit returned by a `trace_code_symbol` query. */
export interface CodeTraceHit {
  kind: string;
  signal: string;
  target_signal: string;
  process_kind: string;
  file: string;
  line: number;
  snippet: string;
  value: string;
  last_change_time: number;
  has_x: boolean;
  has_z: boolean;
}

/** Result payload (`svpp.code_trace/1`) for a source symbol driver/load/declaration query. */
export interface CodeTraceResult {
  schema: "svpp.code_trace/1";
  action: CodeTraceAction | string;
  symbol: string;
  resolved_signal: string | null;
  value_at_time: string;
  query_time: number;
  count: number;
  declaration: CodeTraceHit | null;
  hits: CodeTraceHit[];
}
