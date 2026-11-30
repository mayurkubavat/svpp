// Pure deterministic mock builders for UVM/RAL reports, active-loads traces,
// and candidate RTL patch verification receipts.

import type {
  ActiveLoadsPayload,
  DiffOverlayPayload,
  UvmReportPayload,
  VerifyPatchReceipt,
  WorkspaceSummary,
} from "../types";

export function buildMockActiveLoads(
  state: WorkspaceSummary,
  signal: string,
  time?: number,
): ActiveLoadsPayload {
  const qTime = time ?? state.ui_state.viewport.cursor_primary ?? state.end_time;
  const allSigs = state.scopes.flatMap((sc) => sc.signals);
  const idx = allSigs.findIndex((s) => s.path === signal);
  const nextSig = idx >= 0 && idx + 1 < allSigs.length ? allSigs[idx + 1] : null;
  const loads = nextSig
    ? [
        {
          signal: nextSig.path,
          width: nextSig.width,
          process_kind: "always_ff",
          source_loc: state.source_path ? `${state.source_path}:18` : "demo/x_origin_pipe.sv:18",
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
}

export function buildMockEmptyDiffOverlay(): DiffOverlayPayload {
  return {
    schema: "svpp.diff_overlay/1",
    ref_label: "",
    mismatch_count: 0,
    first_divergence_time: null,
    spans: [],
  };
}

export function buildMockUvmReport(state: WorkspaceSummary): UvmReportPayload {
  const qTime = state.ui_state.viewport.cursor_primary ?? state.end_time;
  const components = state.scopes.map((sc) => ({
    name: sc.scope.split(".").pop() ?? sc.scope,
    path: sc.scope,
    role: "dut_module",
    signal_count: sc.signals.length,
    ports: sc.signals.slice(0, 4).map((s) => s.name),
    connected: true,
  }));
  const ral_registers = state.scopes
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
        loc: `${state.source_path ?? "top.sv"}:1`,
      },
      {
        component: components[0]?.path ?? "uvm_test_top",
        phase: "run_phase",
        action: "drop",
        time: state.end_time,
        count: 0,
        loc: `${state.source_path ?? "top.sv"}:1`,
      },
    ],
    ral_registers,
  };
}

export function buildMockVerifyPatchReceipt(
  state: WorkspaceSummary,
  path: string,
  source: string,
): VerifyPatchReceipt {
  const hasSyntaxError = /\bsyntax_error\b|;;/.test(source) || !/\bmodule\b/.test(source);
  return {
    schema: "svpp.verify_patch/1",
    path: path || state.source_path || "patched.sv",
    verdict: hasSyntaxError ? "FAIL" : "PASS",
    compile_ok: !hasSyntaxError,
    compile_errors: hasSyntaxError
      ? [`${path || "patched.sv"}:1: syntax error in candidate patch`]
      : [],
    assertions_passed: hasSyntaxError ? 0 : 1,
    assertions_failed: 0,
    x_signals_before: 2,
    x_signals_after: hasSyntaxError ? 2 : 0,
    x_eliminated: !hasSyntaxError,
    end_time: hasSyntaxError ? 0 : state.end_time,
    diff_count: hasSyntaxError ? 0 : 1,
    summary: hasSyntaxError
      ? "FAIL: 1 compile error(s)"
      : `PASS: compiled & simulated to t=${state.end_time} (X: 2->0, SVA fail: 0, diffs: 1)`,
  };
}
