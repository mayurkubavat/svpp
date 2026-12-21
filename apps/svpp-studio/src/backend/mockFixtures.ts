// Deterministic browser-preview / Vitest mock fixtures for Coverage, UPF Power,
// SVA Assertions, Compiler Diagnostics, Ollama models, and prompt intent routing.

import type {
  AssertionsReportPayload,
  BreakpointEntry,
  CopilotSettings,
  CopilotThreadDetailPayload,
  CoverageReportPayload,
  DiagnosticsReportPayload,
  OllamaModelInfo,
  OllamaStatusPayload,
  PowerReportPayload,
  PromptIntentKind,
} from "../types";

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

/** Creates the default preview-mode Ollama status payload with local model metadata. */
export function createDefaultMockOllamaStatus(): OllamaStatusPayload {
  return {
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
}

/** Creates the default preview-mode `svAgent` settings object. */
export function createDefaultMockCopilotSettings(): CopilotSettings {
  return {
    mode: "agent",
    keep_alive: "60m",
    custom_instructions: "",
    selected_model: "qwen2.5-coder:7b",
  };
}

/** Creates the initial empty `svAgent` conversation thread list for preview mode. */
export function createDefaultMockThreads(): CopilotThreadDetailPayload[] {
  return [
    {
      id: "thread-1",
      title: "New Chat",
      turn_count: 0,
      compaction_count: 0,
      keep_alive: "60m",
      messages: [],
    },
  ];
}

/** Creates the default preview-mode line and signal breakpoints. */
export function createDefaultMockBreakpoints(): BreakpointEntry[] {
  return [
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

/** Builds a deterministic mock RTL + functional coverage report for preview mode. */
export function buildMockCoverage(designTitle: string): CoverageReportPayload {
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
        crosses: [{ name: "x_rst_x_data", pct: 62.5, covered: 5, total: 8 }],
      },
    ],
    ucis_available: true,
    ucis_xml_preview: `<UCIS version="1.0" design="${designTitle}" overall_pct="76.4" functional_pct="72.5" />`,
  };
}

/** Builds a deterministic mock IEEE 1801 UPF 3.1 power domain report for preview mode. */
export function buildMockPower(): PowerReportPayload {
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

/** Builds a deterministic mock SVA assertion and cover summary for preview mode. */
export function buildMockAssertions(): AssertionsReportPayload {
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

/** Builds a deterministic mock compiler diagnostics report for preview mode. */
export function buildMockDiagnostics(): DiagnosticsReportPayload {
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

/** Classifies a user prompt into conversational vs. evidence-backed debug intent. */
export function classifyMockIntent(question: string): { intent: PromptIntentKind; usedEvidence: boolean } {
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
