// Pure deterministic mock builders for UVM/RAL reports, active-loads traces,
// and candidate RTL patch verification receipts.

import type {
  ActiveLoadsPayload,
  DiffOverlayPayload,
  UvmReportPayload,
  VerifyPatchReceipt,
  WorkspaceSummary,
} from "../types";

/** Builds a deterministic mock active-loads fan-out payload for preview/test mode. */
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

/** Builds an empty `svDiff` mismatch overlay payload. */
export function buildMockEmptyDiffOverlay(): DiffOverlayPayload {
  return {
    schema: "svpp.diff_overlay/1",
    ref_label: "",
    mismatch_count: 0,
    first_divergence_time: null,
    spans: [],
  };
}

/** Synthesizes a preview-mode UVM component, objection, and RAL register report from workspace scopes. */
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

/** Returns an unverified preview receipt when RTL patch verification is triggered outside the native host. */
export function buildMockVerifyPatchReceipt(
  state: WorkspaceSummary,
  path: string,
  _source: string,
): VerifyPatchReceipt {
  return {
    schema: "svpp.verify_patch/2",
    path: path || state.source_path || "patched.sv",
    scope: "snippet",
    verified: false,
    verdict: "UNVERIFIED",
    reason: "preview",
    compile_ok: null,
    compile_errors: [],
    summary: "Preview only. Open the desktop workbench to run the snippet.",
  };
}
